# SPDX-License-Identifier: GPL-3.0-or-later
import http.client
import json
import os
from pathlib import Path
import socket
import struct
import subprocess
import sys
import tempfile
import time


def lan_addr():
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sock:
        sock.connect(('192.0.2.1', 1))  # route selection only: no packet sent
        return sock.getsockname()[0]


def config(root, port):
    return dict(http=dict(bind='0.0.0.0', port=port), streamer=dict(wait=False, wait_s=2),
                logs=dict(ring_lines=1000, max_mib=1), sockets=dict(dir=str(root/'run/sock')),
                dns=dict(servers=['1.1.1.1', '2606:4700:4700::1111']), autoload_offered=False,
                open_browser=False)


def wait_port(port, proc):
    for _ in range(100):
        if proc.poll() is not None:
            raise AssertionError(proc.stderr.read().decode())
        try:
            with socket.create_connection(('127.0.0.1', port), timeout=.2):
                return
        except OSError:
            time.sleep(.02)
    raise AssertionError('manager did not listen')


def request(addr, port, path, method='GET', body=None, **headers):
    c = http.client.HTTPConnection(addr, port, timeout=2)
    try:
        c.request(method, path, None if body is None else json.dumps(body), headers)
        r = c.getresponse()
        return r.status, dict(r.getheaders()), r.read()
    finally:
        c.close()


def ws(addr, port, target):
    sock = socket.create_connection((addr, port), timeout=2)
    sock.sendall((f'GET {target} HTTP/1.1\r\nHost: {addr}:{port}\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n'
                  'Sec-WebSocket-Version: 13\r\nSec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n\r\n').encode())
    reader = sock.makefile('rb')
    response = reader.readline().strip()
    headers = {}
    while (line := reader.readline()) != b'\r\n':
        assert line
        k, v = line.split(b':', 1)
        headers[k.lower()] = v.strip()
    return sock, reader, response, headers


def frame(reader):
    op, n = reader.read(2)
    if n == 126:
        n, = struct.unpack('!H', reader.read(2))
    return op, reader.read(n)


if __name__ == '__main__':
    exe = sys.argv[1]
    local, lan = '127.0.0.1', lan_addr()
    with tempfile.TemporaryDirectory(prefix='inos-') as tmp:
        root = Path(tmp)
        with socket.socket() as s:
            s.bind((local, 0)); port = s.getsockname()[1]
        cfg = root/'manager.yaml'
        good = json.dumps(config(root, port), indent=2)
        startup = root/'run'/'manager-startup.log'
        for bad, expected in [(good.replace('"bind"', '"unknown"'), 'unknown key'),
                              (good.replace('"max_mib": 1', '"max_mib": 1, "max_mib": 2'), 'duplicate key'),
                              (good.replace('"max_mib": 1', '"max_mib": "1"'), 'logs.max_mib'),
                              (good+'\n---\n{}\n', 'one YAML document'),
                              ('a: &anchor 1\nb: *anchor\n', 'aliases')]:
            cfg.write_text(bad)
            p = subprocess.run([exe,'--root',tmp],capture_output=True,timeout=2)
            assert p.returncode == 1 and f'{cfg}:'.encode() in p.stderr and expected.encode() in p.stderr, p.stderr
            report = startup.read_text().splitlines()
            assert report[-2] == 'Loading settings' and report[-1].startswith('Load settings: ')
            assert expected in report[-1], report
        cfg.write_text(good)
        with socket.socket() as occupied:
            occupied.bind((local, port))
            occupied.listen()
            p = subprocess.run([exe,'--root',tmp],capture_output=True,timeout=2)
            assert p.returncode == 1 and startup.read_text().splitlines()[-1].startswith('Bind manager: errno=')
            assert not (root/'token').exists()
        (root/'token').write_text('not a valid token')
        p = subprocess.run([exe,'--root',tmp],capture_output=True,timeout=2)
        assert p.returncode == 1 and startup.read_text().splitlines()[-1].startswith('Load access token: errno=')
        (root/'token').unlink()
        proc = subprocess.Popen([exe,'--root',tmp],stderr=subprocess.PIPE)
        try:
            wait_port(port,proc)
            get = lambda addr, path, **h: request(addr,port,path,**h)
            post = lambda addr, path, b, **h: request(addr,port,path,'POST',b,**h)
            csrf = {'X-InnerOS':'1'}
            assert get(local,'/api/settings')[0] == 200
            assert startup.read_text().splitlines()[-1] == 'HTTP ready'
            assert get(local,'/api/settings',Host='evil.example')[0] == 403
            assert get(lan,'/api/settings')[0] == 401
            assert get(lan,'/')[0] == 200
            token = (root/'token').read_text()
            assert os.stat(root/'token').st_mode & 0o777 == 0o600
            assert post(lan,'/api/login',{'token':token})[0] == 403
            assert post(lan,'/api/login',{'token':'wrong'},**csrf)[0] == 401
            assert post(lan,'/api/login',{'token':token},Origin='http://evil.example',**csrf)[0] == 403
            status, h, _ = post(lan,'/api/login',{'token':token},**csrf)
            assert status == 204 and 'HttpOnly' in h['Set-Cookie']
            auth = dict(Cookie=h['Set-Cookie'].split(';')[0])
            assert get(lan,'/api/settings',**auth)[0] == 200
            assert post(lan,'/api/settings/token',{},**auth)[0] == 403
            sock, stream, reply, _ = ws(lan,port,'/ws/logs')
            with sock, stream:
                assert b'401' in reply
            sock, stream, reply, h = ws(lan,port,'/ws/logs?from=1&token='+token)
            with sock, stream:
                assert b'101' in reply and h[b'sec-websocket-accept'] == b's3pPLMBiTxaQ9kYGzzhZRbK+xOo='
                op, line = frame(stream)
                assert op == 0x81 and json.loads(line)['seq'] == 1
                sock.sendall(bytes([0x89,0x81,1,2,3,4,ord('a')^1]))
                assert frame(stream) == (0x8a,b'a')
                assert post(local,'/api/settings/token',{},**csrf)[0] == 200
                assert frame(stream)[0] == 0x88
            assert get(lan,'/api/settings',**auth)[0] == 401
            assert (root/'token').read_text() != token
            assert post(local,'/api/upgrade',{},**csrf)[0] == 202
            assert proc.wait(timeout=3) == 0
        finally:
            if proc.poll() is None:
                proc.kill(); proc.wait()
