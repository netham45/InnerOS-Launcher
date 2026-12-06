# SPDX-License-Identifier: GPL-3.0-or-later
import http.client
import io
import json
import os
from pathlib import Path
import socket
import subprocess
import sys
import tarfile
import tempfile
import time

from server import config, lan_addr, request, wait_port

sys.path.insert(0, str(Path(__file__).resolve().parents[2]))
from package.build import emit_table, version_resource


ENDPOINT = '/api/settings/diagnostics'
CSRF = {'X-InnerOS': '1'}
LOCAL = '127.0.0.1'


def fixture_versions(root):
    paths = {'launcher': 'bin/inneros-manager.elf', 'kernel': 'core/lkl-core-ps5.blob',
             'loader': 'bin/loader.elf', 'frontend': 'native/bin/ps5wl-compositor.elf',
             'images': 'installer/provisioner.squashfs'}
    versions = {key: dict(repo=f'test/{key}', tag=f'v0.0.{i}', commit=f'{i:040x}')
                for i, key in enumerate(paths, 1)}
    resources = [(None, dict(path=path, **versions[key], upstream_secret='test-upstream-secret'))
                 for key, path in paths.items()]
    path, record = version_resource(root, resources)
    emit_table(root/'resources.c', [(path, record)])
    assert record['path'] == path.name == 'bundle-versions.json'
    assert 'bundle-versions.json' in (root/'resources.c').read_text()
    sdk = json.loads((Path(__file__).resolve().parents[2]/'configs/sdk.lock.json').read_text())
    return dict(versions, payload_sdk={key: sdk[key] for key in ('name', 'tag')})


def post(addr, port, **headers):
    return request(addr, port, ENDPOINT, 'POST', **headers)


def run(exe, root):
    with socket.socket() as s:
        s.bind((LOCAL, 0))
        port = s.getsockname()[1]
    settings = dict(config(root, port), failed_unit_diag=True, mesa_cache='cold-cache')
    (root/'manager.yaml').write_text(json.dumps(settings))
    versions = fixture_versions(root)
    proc = subprocess.Popen([exe, '--root', str(root)], stderr=subprocess.PIPE)
    try:
        wait_port(port, proc)
        token = (root/'token').read_bytes().strip()
        # Simulate a hand-edited config after startup: export effective, typed
        # settings rather than accidentally including unknown/free-form fields.
        (root/'manager.yaml').write_text(json.dumps(dict(settings, api_key='test-manager-secret')))
        (root/'core/fw').mkdir(parents=True)
        artifacts = {
            'logs/manager.log.1': b'previous rotation\n',
            'logs/loader-test-1.log': b'loader result\n',
            'logs/session-test.log': b'durable session output\n',
            'run/boot.json': b'{"step":1}\n',
            'run/last_session.json': b'{"last_session":{"reason":"shutdown"}}\n',
            'state/test.json': b'{"state":"complete","last_session":{"reason":"shutdown"}}\n',
            'native/log/flight.bin': b'flight\0bytes\n',
            'native/log/crash.log': b'frontend crash\n',
            'core/fw/last-layout.json': (Path(__file__).parent/'fixtures/last-layout.json').read_bytes(),
            'core/fw/last-run.json': b'{"state":"resolved"}\n',
            'core/fw/last-snapshot.json': b'{"runs":[]}\n',
            'core/fw/snapshot-progress': b'page 32\n',
            'core/fw/cache.json': b'{"resolution":{"id":"unresolved"}}\n',
        }
        for path, data in artifacts.items():
            (root/path).write_bytes(data)
        (root/'run/session.conf').write_text('cmdline.extra=token=test-session-secret')
        (root/'configs/test.yaml').write_text('user: {password: test-user-password}')
        (root/'disks/test').mkdir()
        (root/'disks/test/config.raw').write_text('test-password-hash')
        (root/'logs/token.log').symlink_to(root/'token')
        os.link(root/'token', root/'native/log/alias.log')
        os.mkfifo(root/'logs/fifo.log')
        (root/'state/private.txt').write_text('test-state-secret')
        (root/'core/fw/alias.json').symlink_to(root/'token')
        os.mkfifo(root/'core/fw/progress.pipe')

        assert post(LOCAL, port)[0] == 403
        assert post(LOCAL, port, Origin='http://other.example', **CSRF)[0] == 403
        lan = lan_addr()
        assert post(lan, port, **CSRF)[0] == 401
        status, headers, _ = request(lan, port, '/api/login', 'POST', {'token': token.decode()}, **CSRF)
        assert status == 204
        status, headers, payload = post(lan, port, Cookie=headers['Set-Cookie'].split(';')[0], **CSRF)
        assert status == 200, payload
        assert headers['Content-Type'] == 'application/gzip'
        assert headers['Transfer-Encoding'] == 'chunked' and 'Content-Length' not in headers
        assert headers['Cache-Control'] == 'no-store'
        assert headers['Content-Disposition'] == 'attachment; filename="inneros-diagnostics.tar.gz"'
        with tarfile.open(fileobj=io.BytesIO(payload), mode='r:gz') as archive:
            # A plausible firmware layout is archived only as a file. The
            # exporter is shared by host and PS5 and adds no kernel members.
            assert set(archive.getnames()) == {*artifacts, 'NOTICE.txt',
                                                'system.json', 'manager.json', 'logs/manager.log',
                                                'run/manager-startup.log', 'ring.log', 'bundle-versions.json'}
            assert all(m.isfile() and m.mode == 0o600 for m in archive)
            read = lambda name: archive.extractfile(name).read()
            for path, data in artifacts.items():
                assert read(path) == data, path
            assert b'InnerOS manager listening' in read('logs/manager.log')
            assert b'InnerOS manager listening' in read('ring.log')
            assert b'HTTP ready' in read('run/manager-startup.log')
            assert b'may contain sensitive data' in read('NOTICE.txt') and b'NEVER share it publicly' in read('NOTICE.txt')
            assert b'does not read or include the live kernel image' in read('NOTICE.txt')
            assert json.loads(read('bundle-versions.json')) == versions
            system = json.loads(read('system.json'))
            assert system['platform'] == 'host' and system['os'] and system['architecture']
            manager = json.loads(read('manager.json'))
            assert manager['token'] == '[REDACTED]' and 'api_key' not in manager
            assert manager['http'] == settings['http'] and manager['failed_unit_diag'] is True
            assert manager['mesa_cache'] == 'cold-cache' and manager['swap_gib'] == 0
            all_data = b'\n'.join(map(read, archive.getnames()))
            assert token not in all_data
            for secret in (b'test-manager-secret', b'test-session-secret', b'test-user-password', b'test-password-hash',
                           b'test-state-secret', b'test-upstream-secret'):
                assert secret not in all_data

        status, _, page = request(LOCAL, port, '/')
        assert status == 200 and b'Developer diagnostics' in page and b'NEVER share it publicly' in page
        assert b'id="diagnostics-download"' in page and b'aria-describedby="diagnostics-warning"' in page
        status, _, js = request(LOCAL, port, '/app.js')
        assert status == 200 and b'confirm(warning' in js and ENDPOINT.encode() in js

        oversized = root/'logs/huge.log'
        with oversized.open('wb') as f:
            f.truncate(256*1024*1024)
        status, _, body = post(LOCAL, port, **CSRF)
        assert status == 413 and '256 MiB' in json.loads(body)['error']
        oversized.unlink()
        for i in range(256):
            (root/f'logs/extra-{i}.log').touch()
        status, _, body = post(LOCAL, port, **CSRF)
        assert status == 413 and '256 files' in json.loads(body)['error']
        for i in range(256):
            (root/f'logs/extra-{i}.log').unlink()

        # An error after the headers must not look like a successful short
        # download. Keep enough uncompressible data to fill the send buffer.
        oversized.write_bytes(os.urandom(8*1024*1024))
        client = http.client.HTTPConnection(LOCAL, port, timeout=3)
        try:
            client.request('POST', ENDPOINT, headers=CSRF)
            response = client.getresponse()
            assert response.status == 200
            oversized.write_bytes(b'')
            try:
                response.read()
            except http.client.IncompleteRead:
                pass
            else:
                raise AssertionError('Truncated source file produced a successful download')
        finally:
            client.close()
        oversized.unlink()
        assert post(LOCAL, port, **CSRF)[0] == 200

        # A stalled download must not hold the export lock indefinitely or
        # block another HTTP client. Leave more data than TCP can buffer.
        oversized.write_bytes(os.urandom(8*1024*1024))
        client = http.client.HTTPConnection(LOCAL, port, timeout=3)
        try:
            start = time.monotonic()
            client.request('POST', ENDPOINT, headers=CSRF)
            response = client.getresponse()
            assert response.status == 200
            assert request(LOCAL, port, '/api/status')[0] == 200
            assert post(LOCAL, port, **CSRF)[0] == 409
            oversized.unlink()  # The first export retains its open file.
            while True:
                status, _, _ = post(LOCAL, port, **CSRF)
                if status == 200:
                    break
                assert status == 409 and time.monotonic() - start < 3, status
                time.sleep(.05)
            assert time.monotonic() - start < 3, 'Export exceeded the test deadline'
            try:
                response.read()
            except http.client.IncompleteRead:
                pass
            else:
                raise AssertionError('Timed-out stream reported a successful download')
        finally:
            client.close()
    finally:
        proc.terminate()
        proc.wait(timeout=3)


if __name__ == '__main__':
    with tempfile.TemporaryDirectory(prefix='inos-diagnostics-') as tmp:
        run(sys.argv[1], Path(tmp))
    print('Developer diagnostics archive, access controls, redaction, bounds, and streaming deadline passed')
