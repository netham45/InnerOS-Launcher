# SPDX-License-Identifier: GPL-3.0-or-later
import http.server
import hashlib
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

import no_reboot
from build import ASSETS, PROFILED, ROOT, ReleaseRedirect, download, emit_table, file_sha256, private_release, tile_resources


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
            expected.append(dict(name=name,path=dest,size=len(data),repo=repo,tag=tag,commit='a'*40,
                                 sha256=hashlib.sha256(data).hexdigest()))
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
    expected.append(dict(name='component-features.json',path='component-features.json',size=len(feature_data),
                         sha256=hashlib.sha256(feature_data).hexdigest()))
    assert json.loads((out/'bundle-contents.json').read_text())=={'profile':'profiled','resources':expected}
    src_table=(out/'resources.c').read_text()
    assert src_table.count('.incbin')==len(expected)+1 and 'SHA256SUMS' not in src_table
    assert any(line.lstrip().startswith('{"bin/discover.elf",') and '0755,' in line
               for line in src_table.splitlines())
    assert src_table.count('.pushsection .rodata.inneros_assets,')==len(expected)+1
    assert not (out/'inneros-launcher.elf').exists()
    # The release profile takes the core's and the frontend's "release-" files, installs them under the same names, and shares the rest.
    release = [*cmd[:-1], str(root/'release'), '--profile', 'release']
    p = subprocess.run(release, cwd=ROOT, capture_output=True, text=True, timeout=3)
    assert p.returncode == 1 and 'release-core.manifest.json' in p.stderr    # a pinned core without a release build
    for key in PROFILED:
        manifest, assets = ASSETS[key]
        src = releases/f'example/{key}/v0.0.1'
        contents = json.loads((src/manifest).read_text())
        for entry in contents['files']:
            if entry['name'] in assets:
                data = b'release ' + entry['name'].encode()
                (src/f'release-{entry["name"]}').write_bytes(data)
                entry['size'] = len(data)
        (src/f'release-{manifest}').write_text(json.dumps(contents))
    p = subprocess.run(release, cwd=ROOT, capture_output=True, text=True, timeout=3)
    assert p.returncode == 1 and 'in a release launcher' in p.stderr         # profiled files under the release names
    for key in PROFILED:
        path = releases/f'example/{key}/v0.0.1/release-{ASSETS[key][0]}'
        path.write_text(json.dumps(dict(json.loads(path.read_text()), profile='release')))
    subprocess.run(release, cwd=ROOT, check=True, timeout=3)
    staged = json.loads((root/'release/bundle-contents.json').read_text())
    assert staged['profile'] == 'release' and [r['path'] for r in staged['resources']] == [r['path'] for r in expected]
    for now, before in zip(staged['resources'], expected):
        group = now.get('repo', '').removeprefix('example/')
        assert (now['sha256'] != before['sha256']) == (group in PROFILED), now
        if group in PROFILED:
            assert now['sha256'] == hashlib.sha256(b'release ' + now['name'].encode()).hexdigest()
    assert '"profile=release ' in (root/'release/resources.c').read_text() and '"profile=profiled ' in src_table
    # Without a usbipd release the pin is null (or missing) and the bundle omits it.
    pinned = json.loads(pins.read_text())
    for name, records in [('null', dict(pinned, usbipd=None)),
                          ('absent', {key: pin for key, pin in pinned.items() if key != 'usbipd'})]:
        without = root/f'pins-{name}.json'
        without.write_text(json.dumps(records))
        subprocess.run([*cmd[:4], str(without), *cmd[5:-1], str(root/name)], cwd=ROOT, check=True, timeout=3)
        staged = json.loads((root/name/'bundle-contents.json').read_text())['resources']
        assert [asset for asset in staged if asset['name'] != 'component-features.json'] == \
            [asset for asset in expected if asset['name'] not in ('usbipd.elf', 'component-features.json')]
    discover = next(asset for asset in expected if asset['name'] == 'discover.elf')
    payload = releases/discover['repo']/discover['tag']/discover['name']
    data = payload.read_bytes()
    payload.write_bytes(b'wrong size')
    p=subprocess.run(cmd,cwd=ROOT,capture_output=True,text=True,timeout=3)
    assert p.returncode==1 and 'wrong asset size' in p.stderr
    manifest = releases/'example/loader/v0.0.1/loader.manifest.json'
    contents = json.loads(manifest.read_text())
    contents['files'] = [entry for entry in contents['files'] if entry['name'] != 'discover.elf']
    manifest.write_text(json.dumps(contents))
    payload.write_bytes(data)
    p=subprocess.run(cmd,cwd=ROOT,capture_output=True,text=True,timeout=3)
    assert p.returncode==1 and 'missing runtime asset discover.elf' in p.stderr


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
    emit_table(table, [(file, dict(path=path, name=file.name, sha256=file_sha256(file))) for file, path in icons])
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


def no_reboot_demands(root):
    no_reboot.check(no_reboot.files(ROOT))
    text = root/'text'
    for demand in (b'Restart the PS5 and try again.', b'\0x\0reboot the PS5\0', b'Close other apps or restart the console.', b'please power-cycle your console', b'cleanup incomplete; reboot required'):
        text.write_bytes(demand)
        try: no_reboot.check([text])
        except ValueError: pass
        else: raise AssertionError(demand)
    text.write_bytes(b''.join(b'\0' + line + b'\n\0' for line in no_reboot.LINUX_LOG))
    no_reboot.check([text])
    text.write_bytes(b'Run the jailbreak with its kernel unlock and rest mode step; rest and resume the console; let the console rest and resume; read after the reboot; restart the console log; Linux restarts; Turn off the console output')
    no_reboot.check([text])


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
    no_reboot_demands(root)
    reject_tls(root)
