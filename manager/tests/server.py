# SPDX-License-Identifier: GPL-3.0-or-later
import http.client
import json
import os
from pathlib import Path
import re
import socket
import struct
import subprocess
import sys
import tempfile
import time


PF_NAMES = ('core_rec', 'core_prof', 'core_coord', 'comp', 'gpud', 'radv', 'venus', 'hcpu', 'core_hostwait', 'gasp')
PF_TARGETS = 'kwin_wayland,Xwayland,Borderlands4.exe'
bad_pf_targets = [None, True, 1, [], {}, 'a,', ',a', 'a,,b', 'a b', 'a/b', 'a\nb', 'é', 'x'*64,
                  'Borderlands4.exe,' + 'x'*64, ','.join(['abcdefghijklmn']*18)]

def lan_addr():
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sock:
        sock.connect(('192.0.2.1', 1))  # route selection only: no packet sent
        return sock.getsockname()[0]


def config(root, port):
    return dict(http=dict(bind='0.0.0.0', port=port), streamer=dict(wait_for_pc_collector=False),
                logs=dict(ring_lines=1000, max_mib=1), sockets=dict(dir=str(root/'run/sock')),
                dns=dict(servers=['1.1.1.1', '2606:4700:4700::1111']), autoload_offered=False)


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


def ws(addr, port, target, cookie=None):
    sock = socket.create_connection((addr, port), timeout=2)
    auth = f'Cookie: {cookie}\r\n' if cookie else ''
    sock.sendall((f'GET {target} HTTP/1.1\r\nHost: {addr}:{port}\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n'
                  f'Sec-WebSocket-Version: 13\r\nSec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n{auth}\r\n').encode())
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
    session_test = sys.argv[2]
    for mask, targets in ((0, ''), (255, 'Borderlands4.exe'), (0b10001001, 'wineserver,Xwayland,kwin_wayland')):
        result = subprocess.run([session_test, 'pf-env', str(mask), targets], capture_output=True, timeout=2)
        assert result.returncode == 0, result.stderr
        expected = ','.join(name for i, name in enumerate(PF_NAMES) if mask & (1 << i))
        lines = result.stdout.splitlines()
        assert f'INNEROS_PF={expected}'.encode() in lines
        target_lines = [line for line in lines if line.startswith(b'INNEROS_PF_TARGETS=')]
        assert target_lines == ([f'INNEROS_PF_TARGETS={targets}'.encode()] if targets else []), target_lines
    local, lan = '127.0.0.1', lan_addr()
    with tempfile.TemporaryDirectory(prefix='inos-') as tmp:
        root = Path(tmp)
        with socket.socket() as s:
            s.bind((local, 0)); port = s.getsockname()[1]
        cfg = root/'manager.yaml'
        good = json.dumps(config(root, port), indent=2)
        bad_cpus = [None, True, 13, 16, '16', 'ALL', '', {'mode':'all'}]
        bad_cache_names = [None, True, 42, '', '.', '..', 'a/b', 'a\\b', 'a b', 'é', 'x'*65]
        bad_boolean_values = [None, 0, 1, 'true', '', {}]
        launch_toggles = ('failed_unit_diag',)
        for bad, expected in [(good.replace('"bind"', '"unknown"'), 'unknown key'),
                              (good.replace('"max_mib": 1', '"max_mib": 1, "max_mib": 2'), 'duplicate key'),
                              (good.replace('"max_mib": 1', '"max_mib": "1"'), 'logs.max_mib'),
                              (good+'\n---\n{}\n', 'one YAML document'),
                              ('a: &anchor 1\nb: *anchor\n', 'aliases'),
                              *((json.dumps(dict(config(root,port), mesa_cache=value)), 'mesa_cache') for value in bad_cache_names),
                              *((json.dumps(dict(config(root,port), **{key:value})), key)
                                for key in launch_toggles for value in bad_boolean_values),
                              *((json.dumps(dict(config(root,port), profiling={key:value})), f'profiling.{key}')
                                for key in PF_NAMES for value in bad_boolean_values),
                              (json.dumps(dict(config(root,port), profiling={'unknown':True})), 'profiling.unknown'),
                              *((json.dumps(dict(config(root,port), disk={'bfs_batch':value})), 'disk.bfs_batch')
                                for value in bad_boolean_values),
                              (json.dumps(dict(config(root,port), disk={'unknown':True})), 'disk.unknown'),
                              (json.dumps(dict(config(root,port), profiling=[])), 'profiling: expected mapping'),
                              *((json.dumps(dict(config(root,port), profiling={'targets':value})), 'profiling.targets')
                                for value in bad_pf_targets),
                              *((json.dumps(dict(config(root,port), cpus=value)), 'cpus') for value in bad_cpus)]:
            cfg.write_text(bad)
            p = subprocess.run([exe,'--root',tmp],capture_output=True,timeout=2)
            assert p.returncode == 1 and f'{cfg}:'.encode() in p.stderr and expected.encode() in p.stderr, p.stderr
            report = p.stderr.decode().splitlines()
            assert report[-2] == 'Loading settings' and report[-1].startswith('Load settings: ')
            assert expected in report[-1], report
        cfg.write_text(good)
        with socket.socket() as occupied:
            occupied.bind((local, port))
            occupied.listen()
            p = subprocess.run([exe,'--root',tmp],capture_output=True,timeout=2)
            assert p.returncode == 1 and p.stderr.decode().splitlines()[-1].startswith('Bind manager: errno=')
            assert not (root/'token').exists()
        for invalid in ('not a valid code', '0OI1LABC', 'x'*64):
            (root/'token').write_text(invalid)
            p = subprocess.run([exe,'--root',tmp],capture_output=True,timeout=2)
            assert p.returncode == 1 and p.stderr.decode().splitlines()[-1].startswith('Load access token: errno=')
        old_token = 'deadbeef'*8
        (root/'token').write_text(old_token)
        cfg.write_text(json.dumps(dict(config(root,port), open_browser=False, venus_linear={'obsolete': True}, streamer=dict(wait=True, wait_s=2))))
        assets = root/'assets'
        assets.mkdir()
        tile_assets = Path(__file__).resolve().parents[2]/'assets/tiles/ps5'
        images = {name: (tile_assets/name).read_bytes() for name in ('inneros.png', 'kubuntu.png')}
        for name, image in images.items():
            (assets/name).write_bytes(image)
        proc = subprocess.Popen([exe,'--root',tmp],stderr=subprocess.PIPE)
        try:
            wait_port(port,proc)
            get = lambda addr, path, **h: request(addr,port,path,**h)
            post = lambda addr, path, b, **h: request(addr,port,path,'POST',b,**h)
            csrf = {'X-InnerOS':'1'}
            status, _, body = get(local,'/api/settings')
            settings = json.loads(body)
            assert status == 200 and settings['can_rotate_token'] and settings['swap_gib'] == 0
            assert 'open_browser' not in settings and settings['cpus'] == 'game'
            migrated = json.loads(cfg.read_text())
            assert 'open_browser' not in migrated and 'venus_linear' not in migrated and migrated['cpus'] == 'game'
            assert settings['mesa_cache'] == migrated['mesa_cache'] == 'cache'
            assert settings['failed_unit_diag'] is migrated['failed_unit_diag'] is False
            assert settings['streamer'] == migrated['streamer'] == {'wait_for_pc_collector':False}
            assert settings['profiling'] == migrated['profiling'] == dict(dict.fromkeys(PF_NAMES, True), targets=PF_TARGETS)
            assert migrated['disk'] == {'bfs_batch':True,'prealloc':False}
            assert settings['disk'] == {'bfs_batch':True,'bfs_batch_supported':False,'prealloc':False,'prealloc_supported':False}
            change = {'bind':'0.0.0.0','wait_for_pc_collector':False}
            assert post(local,'/api/settings',dict(change,cpus='all'))[0] == 403


            for mode in ('all', 'game', 'all'):
                assert post(local,'/api/settings',dict(change,cpus=mode),**csrf)[0] == 204
                assert json.loads(cfg.read_text())['cpus'] == mode
                assert json.loads(get(local,'/api/settings')[2])['cpus'] == mode
            for value in [*bad_cpus, 'game\0all']:
                assert post(local,'/api/settings',dict(change,cpus=value),**csrf)[0] == 400
            for name in ('x'*64, 'Cold.01_test-cache'):
                assert post(local,'/api/settings',dict(change,mesa_cache=name),**csrf)[0] == 204
                assert json.loads(cfg.read_text())['mesa_cache'] == name
                assert json.loads(get(local,'/api/settings')[2])['mesa_cache'] == name
            for value in [*bad_cache_names, 'cache\0bad']:
                assert post(local,'/api/settings',dict(change,mesa_cache=value),**csrf)[0] == 400
            for enabled in (True, False, True):
                assert post(local,'/api/settings',dict(change,failed_unit_diag=enabled),**csrf)[0] == 204
                assert json.loads(cfg.read_text())['failed_unit_diag'] is enabled
                assert json.loads(get(local,'/api/settings')[2])['failed_unit_diag'] is enabled
            for value in bad_boolean_values:
                assert post(local,'/api/settings',dict(change,failed_unit_diag=value),**csrf)[0] == 400
            for enabled in (False, True, False, True):
                assert post(local,'/api/settings',dict(change,disk={'bfs_batch':enabled}),**csrf)[0] == 204
                assert json.loads(cfg.read_text())['disk'] == {'bfs_batch':enabled,'prealloc':False}
                assert json.loads(get(local,'/api/settings')[2])['disk']['bfs_batch'] is enabled
            for value in [*bad_boolean_values[1:], {'bfs_batch':None}, {'bfs_batch':1}, {'bfs_batch':True,'x':1}, {}]:
                assert post(local,'/api/settings',dict(change,disk=value),**csrf)[0] == 400
            assert post(local,'/api/settings',change,**csrf)[0] == 204 and json.loads(cfg.read_text())['disk'] == {'bfs_batch':True,'prealloc':False}
            for enabled in (False, False):        # disk.prealloc: its own boolean, alone or with bfs_batch. Turning it ON is gated on the startup probe and disk_written_v1 (neither holds in this host test); off is always accepted
                assert post(local,'/api/settings',dict(change,disk={'prealloc':enabled}),**csrf)[0] == 204
                assert json.loads(cfg.read_text())['disk'] == {'bfs_batch':True,'prealloc':enabled}
                got = json.loads(get(local,'/api/settings')[2])['disk']
                assert got['prealloc'] is enabled and got['prealloc_supported'] is False
            for value in ({'prealloc':True}, {'bfs_batch':False,'prealloc':True}):
                assert post(local,'/api/settings',dict(change,disk=value),**csrf)[0] == 409
                assert json.loads(cfg.read_text())['disk'] == {'bfs_batch':True,'prealloc':False}
            assert post(local,'/api/settings',dict(change,disk={'bfs_batch':False,'prealloc':False}),**csrf)[0] == 204
            assert json.loads(cfg.read_text())['disk'] == {'bfs_batch':False,'prealloc':False}
            for value in [{'prealloc':None}, {'prealloc':1}, {'prealloc':'true'}, {'prealloc':True,'x':1}, {'bfs_batch':True,'prealloc':0}]:
                assert post(local,'/api/settings',dict(change,disk=value),**csrf)[0] == 400
            assert post(local,'/api/settings',dict(change,disk={'bfs_batch':True,'prealloc':False}),**csrf)[0] == 204
            assert settings['panic'] == {'mode':'park','test':False,'synth':False,'panic':False}
            for mode in ('graceful', 'immediate', 'park'):
                assert post(local,'/api/settings',dict(change,panic={'mode':mode}),**csrf)[0] == 204
                assert json.loads(cfg.read_text())['panic'] == {'mode':mode,'test':False,'synth':False,'panic':False}
                assert json.loads(get(local,'/api/settings')[2])['panic']['mode'] == mode
            for value in ({'mode':'Park'}, {'mode':'park\0x'}, {'mode':1}, {'test':1}, {'unknown':True}, {'synth':True}, {'panic':True}, {'test':False,'synth':True}, [], 'park'):
                assert post(local,'/api/settings',dict(change,panic=value),**csrf)[0] == 400
            assert post(local,'/api/settings',dict(change,panic={'mode':'graceful','test':True,'synth':True,'panic':True}),**csrf)[0] == 204
            assert json.loads(cfg.read_text())['panic'] == {'mode':'graceful','test':True,'synth':True,'panic':True}
            assert post(local,'/api/settings',dict(change,panic={'test':False}),**csrf)[0] == 204
            assert json.loads(cfg.read_text())['panic'] == {'mode':'graceful','test':False,'synth':False,'panic':False}
            assert post(local,'/api/settings',dict(change,panic={'mode':'park'}),**csrf)[0] == 204
            for key in PF_NAMES:
                assert post(local,'/api/settings',dict(change,profiling={key:False}),**csrf)[0] == 204
                assert json.loads(cfg.read_text())['profiling'][key] is False
                assert json.loads(get(local,'/api/settings')[2])['profiling'][key] is False
            assert json.loads(cfg.read_text())['profiling'] == dict(dict.fromkeys(PF_NAMES,False), targets=PF_TARGETS)
            for key in PF_NAMES:
                assert post(local,'/api/settings',dict(change,profiling={key:True}),**csrf)[0] == 204
            for value in bad_boolean_values:
                for key in PF_NAMES:
                    assert post(local,'/api/settings',dict(change,profiling={key:value}),**csrf)[0] == 400
            for value in (None, [], True, 'all', {'unknown':True}):
                assert post(local,'/api/settings',dict(change,profiling=value),**csrf)[0] == 400
            assert post(local,'/api/settings',dict(change,profiling={'comp':False,'radv':False}),**csrf)[0] == 204
            expected_pf = dict(dict.fromkeys(PF_NAMES,True), targets=PF_TARGETS)
            expected_pf.update(comp=False,radv=False)
            for value in [*bad_pf_targets, 'a\0b']:
                assert post(local,'/api/settings',dict(change,profiling={'targets':value}),**csrf)[0] == 400
            assert json.loads(cfg.read_text())['profiling']['targets'] == PF_TARGETS
            for value in ('wineserver,Xwayland,kwin_wayland', 'a', '', 'x'*15, 'x'*16, 'x'*63, 'Borderlands4.exe0,wineserver',
                          ','.join(['abcdefghijklmn']*17), PF_TARGETS):
                assert post(local,'/api/settings',dict(change,profiling={'targets':value}),**csrf)[0] == 204
                assert json.loads(cfg.read_text())['profiling']['targets'] == value
                assert json.loads(get(local,'/api/settings')[2])['profiling']['targets'] == value
            assert json.loads(cfg.read_text())['profiling'] == expected_pf
            assert post(local,'/api/settings',change,**csrf)[0] == 204
            assert json.loads(cfg.read_text())['cpus'] == 'all'
            assert json.loads(cfg.read_text())['mesa_cache'] == 'Cold.01_test-cache'
            assert json.loads(cfg.read_text())['failed_unit_diag'] is True
            assert json.loads(get(local,'/api/settings')[2])['failed_unit_diag'] is True
            assert json.loads(get(local,'/api/settings')[2])['profiling'] == expected_pf
            assert json.loads(get(local,'/api/status')[2])['phase'] == 'idle'
            assert not (root/'run/manager-startup.log').exists()
            assert get(local,'/api/settings',Host='evil.example')[0] == 403
            assert get(lan,'/api/settings')[0] == 401
            status, _, html = get(lan,'/')
            assert status == 200
            for fragment in (b'id="installations-title"', b'data-panel="settings-panel"', b'id="autoload-setting"',
                             b'id="access-code"', b'maxlength="8"', b'Wait for the PC log collector', b'id="run-steps"'):
                assert fragment in html, fragment
            assert b'open_browser' not in html and b'Linux on your PS5' not in html and b'Wait for a log viewer' not in html
            assert html.count(b'name="swap_gib"') == 1 and b'id="settings-swap"' in html
            cpu_toggle = re.search(rb'<label[^>]*>[^<]*<span>Use all CPU cores<small>(.*?)</small></span><input ([^>]*)></label>', html)
            assert cpu_toggle and b'all 16 CPU threads' in cpu_toggle[1] and b'13 game cores only' in cpu_toggle[1]
            assert b'name="cpus" type="checkbox"' in cpu_toggle[2] and b'checked' not in cpu_toggle[2]
            assert b'Shader cache folder' in html and b'name="mesa_cache" type="text"' in html
            for key in launch_toggles:
                toggle = re.search(rb'<input name="%s" type="checkbox"[^>]*>' % key.encode(), html)
                assert toggle and b'checked' not in toggle[0]
            assert b'<h2>Profiling</h2>' in html
            for key in PF_NAMES:
                assert html.count(f'name="{key}" type="checkbox"'.encode()) == 1
            assert html.count(b'name="pf_targets" type="text"') == 1 and b'value="kwin_wayland,Xwayland,Borderlands4.exe"' in html
            status, _, js = get(lan,'/app.js')
            assert status == 200 and b"f.cpus.checked = cfg.cpus === 'all'" in js
            assert b"cpus:f.cpus.checked ? 'all' : 'game'" in js
            assert b'for (const name of profilingNames) f[name].checked = cfg.profiling[name]' in js
            assert b'for (const name of profilingNames) profiling[name] = f[name].checked' in js
            assert b'f.pf_targets.value = cfg.profiling.targets' in js
            assert b'profiling.targets = f.pf_targets.value.trim()' in js
            for name, image in images.items():
                status, headers, body = get(lan,'/assets/'+name)
                assert status == 200 and headers['Content-Type'] == 'image/png' and body == image
            status, _, css = get(lan,'/app.css')
            assert status == 200 and b'.card[data-distro="kubuntu"]' in css and b'url("/assets/kubuntu.png")' in css
            assert get(lan,'/assets/../token.png')[0] == 404
            token = (root/'token').read_text()
            assert re.fullmatch(r'[2-9A-HJ-NP-Z]{8}',token) and settings['token'] == token
            wrong = [value for value in ('AAAAAAAA', 'BBBBBBBB', 'CCCCCCCC') if value != token]
            assert os.stat(root/'token').st_mode & 0o777 == 0o600
            assert post(lan,'/api/login',{'token':token})[0] == 403
            assert post(lan,'/api/login',{'token':'wrong'},**csrf)[0] == 401
            assert post(lan,'/api/login',{'token':token},Origin='http://evil.example',**csrf)[0] == 403
            status, h, _ = post(lan,'/api/login',{'token':token},**csrf)
            assert status == 204 and 'HttpOnly' in h['Set-Cookie']
            auth = dict(Cookie=h['Set-Cookie'].split(';')[0])
            assert re.fullmatch(r'inneros=[a-f0-9]{32}',auth['Cookie'])
            assert get(lan,'/api/settings',Cookie='inneros='+token)[0] == 401
            status, _, body = get(lan,'/api/settings',**auth)
            assert status == 200 and not json.loads(body)['can_rotate_token']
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
                for _ in range(3):  # Four failures including the earlier bad login.
                    assert post(lan,'/api/login',{'token':wrong[0]},**csrf)[0] == 401
                other, reader, reply, _ = ws(lan,port,'/ws/logs?token='+wrong[1])
                with other, reader:
                    assert b'401' in reply
                assert post(lan,'/api/login',{'token':token},**csrf)[0] == 429
                other, reader, reply, _ = ws(lan,port,'/ws/logs?token='+token)
                with other, reader:
                    assert b'429' in reply
                assert get(lan,'/api/settings',**auth)[0] == 200
                assert get(local,'/api/settings')[0] == 200
                other, reader, reply, _ = ws(lan,port,'/ws/logs',auth['Cookie'])
                with other, reader:
                    assert b'101' in reply
                while (reply := frame(stream))[0] == 0x81:
                    assert json.loads(reply[1])['source'] == 'manager'
                assert reply == (0x8a,b'a')
                assert post(local,'/api/settings/token',{},**csrf)[0] == 200
                assert frame(stream)[0] == 0x88
            assert get(lan,'/api/settings',**auth)[0] == 401
            rotated = (root/'token').read_text()
            assert re.fullmatch(r'[2-9A-HJ-NP-Z]{8}',rotated) and rotated != token
            assert post(lan,'/api/login',{'token':old_token},**csrf)[0] == 401
            assert post(lan,'/api/login',{'token':rotated},**csrf)[0] == 204
            assert post(local,'/api/upgrade',{},**csrf)[0] == 202
            assert proc.wait(timeout=3) == 0
            proc = subprocess.Popen([exe,'--root',tmp],stderr=subprocess.PIPE)
            wait_port(port,proc)
            assert get(lan,'/api/settings',**auth)[0] == 401
            settings = json.loads(get(local,'/api/settings')[2])
            assert settings['token'] == rotated and settings['cpus'] == 'all'
            assert settings['profiling'] == expected_pf
            assert post(lan,'/api/login',{'token':rotated},**csrf)[0] == 204
            assert post(local,'/api/upgrade',{},**csrf)[0] == 202
            assert proc.wait(timeout=3) == 0
        finally:
            if proc.poll() is None:
                proc.kill(); proc.wait()
