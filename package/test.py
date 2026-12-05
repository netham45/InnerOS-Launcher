# SPDX-License-Identifier: GPL-3.0-or-later
import http.server
import io
import json
import os
from pathlib import Path
import socket
import ssl
import subprocess
import tempfile
import struct
import threading
import urllib.error
import urllib.request
from unittest.mock import patch

from build import ASSETS, ROOT, ReleaseRedirect, download, emit_table, private_release, tile_resources


def configure(root):
    pins = root/'pins.json'
    release = root/'releases'
    records = {key: {'repo': f'example/{key}', 'tag': 'v0.0.1'} for key in ASSETS}
    pins.write_text(json.dumps(records))
    expected = []
    for key,(manifest,assets) in ASSETS.items():
        repo, tag = records[key]['repo'], records[key]['tag']
        src = release / repo / tag
        src.mkdir(parents=True)
        files=[]
        for name,dest in assets.items():
            data = (repo + '/' + name).encode()
            (src/name).write_bytes(data)
            files.append(dict(name=name,size=len(data)))
            expected.append(dict(name=name,path=dest,size=len(data),repo=repo,tag=tag,commit='a'*40))
        files.append(dict(name='SHA256SUMS',size=123))  # informational, never embedded or fetched
        contents = dict(repo=repo,commit='a'*40,files=files,build_inputs={})
        if key == 'core':
            contents['features'] = ['disk_stripe_v1']
        (src/manifest).write_text(json.dumps(contents))
    return pins,release,expected


def run_fixtures(root):
    pins,releases,expected=configure(root)
    out=root/'output'
    cmd=['bash','package/build.sh','--dry-run','--pins',str(pins),'--fixture-dir',str(releases),'--out',str(out)]
    subprocess.run(cmd,cwd=ROOT,check=True,timeout=3)
    feature_data = (out/'downloads/component-features.json').read_bytes()
    assert json.loads(feature_data) == {'core':['disk_stripe_v1'], 'frontend':[]}
    expected.append(dict(name='component-features.json',path='component-features.json',size=len(feature_data)))
    assert json.loads((out/'bundle-contents.json').read_text())=={'resources':expected}
    src=(out/'resources.c').read_text()
    assert src.count('.incbin')==len(expected) and 'SHA256SUMS' not in src
    assert src.count('.pushsection .rodata.inneros_assets,')==len(expected)
    assert not (out/'inneros-launcher.elf').exists()
    frontend_repo = 'example/frontend'
    artifact = root/'frontend-artifact'
    (releases/frontend_repo/'v0.0.1').rename(artifact)
    artifact_cmd = cmd + ['--frontend-artifact', str(artifact), '--frontend-run-id', '123', '--frontend-commit']
    subprocess.run(artifact_cmd + ['a'*40], cwd=ROOT, check=True, timeout=3)
    assert json.loads((out/'bundle-contents.json').read_text()) == {'resources': [
        dict(asset, tag=None, artifact_run_id=123) if asset.get('repo') == frontend_repo else asset
        for asset in expected
    ]}
    p = subprocess.run(artifact_cmd + ['b'*40], cwd=ROOT, capture_output=True, text=True, timeout=3)
    assert p.returncode == 1 and 'commit does not match' in p.stderr

    kernel_artifact = root/'kernel-artifact'
    for group in ('core', 'loader'):
        pin = json.loads(pins.read_text())[group]
        target = kernel_artifact/group
        target.parent.mkdir(parents=True, exist_ok=True)
        (releases/pin['repo']/pin['tag']).rename(target)
    kernel_cmd = artifact_cmd + ['a'*40, '--kernel-artifact', str(kernel_artifact),
                                 '--kernel-run-id', '456', '--kernel-commit']
    subprocess.run(kernel_cmd + ['a'*40], cwd=ROOT, check=True, timeout=3)
    assert json.loads((out/'bundle-contents.json').read_text()) == {'resources': [
        dict(asset, tag=None, artifact_run_id=456)
        if asset.get('repo') in ('example/core', 'example/loader')
        else dict(asset, tag=None, artifact_run_id=123) if asset.get('repo') == frontend_repo else asset
        for asset in expected
    ]}
    p = subprocess.run(kernel_cmd + ['b'*40], cwd=ROOT, capture_output=True, text=True, timeout=3)
    assert p.returncode == 1 and 'commit does not match' in p.stderr

    for group in ('core', 'loader'):
        pin = json.loads(pins.read_text())[group]
        target = releases/pin['repo']/pin['tag']
        target.parent.mkdir(parents=True, exist_ok=True)
        (kernel_artifact/group).rename(target)

    first = expected[0]
    (releases/first['repo']/first['tag']/first['name']).write_bytes(b'wrong size')
    p=subprocess.run(cmd,cwd=ROOT,capture_output=True,text=True,timeout=3)
    assert p.returncode==1 and 'wrong asset size' in p.stderr


def check_tiles(root):
    icons = list(tile_resources(root))
    names = {'icon0', 'inneros', 'debian', 'ubuntu', 'kubuntu', 'fedora', 'bazzite'}
    assert {path for _, path in icons} == {f'assets/{name}.png' for name in names}
    assert len(icons) == len(names)
    for file, _ in icons:
        data = file.read_bytes()
        assert len(data) < 1048576
        assert data.startswith(b'\x89PNG\r\n\x1a\n\x00\x00\x00\x0dIHDR')
        assert struct.unpack('!IIBBBBB', data[16:29]) == (512, 512, 8, 2, 0, 0, 0)
    table = root/'tile-resources.c'
    emit_table(table, [(file, dict(path=path, name=file.name)) for file, path in icons])
    text = table.read_text()
    assert text.count('.incbin') == len(names)
    assert all(f'"assets/{name}.png"' in text for name in names)


def reject_non_github(root):
    for url in ['http://github.com/o/r', 'https://example.org/o/r', 'https://github.com@example.org/o/r',
                'https://github.com:444/o/r', 'https://github.com.example.org/o/r']:
        try: download(url,root/'asset',40,True)
        except ValueError as error: assert 'Refused non-GitHub HTTPS URL' in str(error)
        else: raise AssertionError(url)
    try: ReleaseRedirect().redirect_request(None,None,302,'',{},'https://example.org/injected')
    except ValueError: pass
    else: raise AssertionError('Non-GitHub redirect accepted')


def authenticate_private_release(root):
    requests = []

    def open_request(request, *, timeout):
        requests.append((request.full_url, request.get_header('Accept')))
        assert timeout == 30 and request.get_header('Authorization') == 'Bearer read-token'
        if '/tags/' in request.full_url:
            return io.BytesIO(b'{"assets":[{"name":"file.bin","id":123}]}')
        redirect = ReleaseRedirect().redirect_request(
            request, None, 302, '', {}, 'https://release-assets.githubusercontent.com/file.bin?signed=yes'
        )
        assert not redirect.has_header('Authorization')
        return io.BytesIO(b'asset')

    with patch('urllib.request.OpenerDirector.open', side_effect=open_request):
        fetch_asset = private_release('netham45/InnerOS-Kernel', 'v0.1.0', 'read-token')
        destination = root/'file.bin'
        fetch_asset('file.bin', destination, 5, True)
        assert destination.read_bytes() == b'asset'
    base = 'https://api.github.com/repos/netham45/InnerOS-Kernel/releases'
    assert requests == [
        (base + '/tags/v0.1.0', 'application/vnd.github+json'),
        (base + '/assets/123', 'application/octet-stream'),
    ]


def reject_tls(root):
    key, cert = root/'key.pem', root/'cert.pem'
    subprocess.run(['openssl','req','-x509','-newkey','ec','-pkeyopt','ec_paramgen_curve:prime256v1','-noenc',
                    '-subj','/CN=github.com','-keyout',str(key),'-out',str(cert),'-days','1'],
                   check=True,capture_output=True,timeout=3)
    server = http.server.ThreadingHTTPServer(('127.0.0.1',0),http.server.BaseHTTPRequestHandler)
    context=ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER); context.load_cert_chain(cert,key)
    server.socket=context.wrap_socket(server.socket,server_side=True)
    thread=threading.Thread(target=server.serve_forever,daemon=True); thread.start()
    resolve=socket.getaddrinfo
    def local(addr,port,*args,**kwargs):
        assert (addr,port)==('github.com',443)
        return resolve(*server.server_address,*args,**kwargs)
    try:
        with patch('socket.getaddrinfo',local),patch.dict(os.environ,{'no_proxy':'*','NO_PROXY':'*'}):
            try: download('https://github.com/o/r/releases/download/v1/asset',root/'asset',40,True)
            except urllib.error.URLError as error: assert isinstance(error.reason,ssl.SSLCertVerificationError)
            else: raise AssertionError('Accepted self-signed TLS chain')
    finally:
        server.shutdown(); server.server_close(); thread.join(1)
    assert not (root/'asset').exists()


with tempfile.TemporaryDirectory(prefix='inos-package-') as tmp:
    root=Path(tmp)
    run_fixtures(root)
    check_tiles(root)
    reject_non_github(root)
    authenticate_private_release(root)
    reject_tls(root)
