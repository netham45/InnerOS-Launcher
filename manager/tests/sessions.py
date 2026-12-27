# SPDX-License-Identifier: GPL-3.0-or-later
import json
import os
from pathlib import Path
import signal
import socket
import struct
import subprocess
import sys
import tempfile
import time
from server import config, frame, lan_addr, request, wait_port, ws

LOCAL = '127.0.0.1'
HEAD = {'X-InnerOS':'1'}
MARKER = b'PHASE3_ACK test a=0000000000000000 b=0000000000000001\n'
RELAY = 9641


def recorded(kernel, rel, status):
    path = kernel/'artifacts/ps5'/rel/'ack-markers.log'
    if path.is_file():
        return [line.split(b' ', 1)[1] for line in path.read_bytes().splitlines(keepends=True)
                if b' PHASE3_' in line]
    return [MARKER, b'PHASE3_ACK ring off=0000000000000000 len=0001 ff\n',
            f'PHASE3_RESULT status={status} pid=94 generation=0000000000000001\n'.encode()]


def replay(helper, root, name, lines, terminal):
    path = root/f'{name}.log'
    with socket.socket() as server:
        server.bind((LOCAL, 0)); server.listen(1); server.settimeout(2)
        p = subprocess.Popen([helper,'ack',str(server.getsockname()[1]),str(path)],stdout=subprocess.PIPE)
        with server.accept()[0] as conn:
            conn.settimeout(1)
            for line in lines:
                conn.sendall(line)
                if line.startswith(b'PHASE3_ACK '):
                    assert conn.recv(1) == b'K'
                    assert not path.exists()  # acknowledgments never require a console file
            out, _ = p.communicate(timeout=2)
        assert out.decode().strip() == terminal and p.returncode == (name == 'silence'), out


def ring_log(port):
    sock, stream, reply, _ = ws(LOCAL,port,'/ws/logs?from=1')
    assert b'101' in reply
    lines = []
    with sock, stream:
        sock.settimeout(.2)
        while True:
            try:
                stream.peek(1)
            except TimeoutError:
                break
            sock.settimeout(2)
            op, payload = frame(stream)
            sock.settimeout(.2)
            if op == 0x81:
                event = json.loads(payload)
                if 'text' in event: lines.append(event['text'])
    return '\n'.join(lines)

def script(path, body):
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text('#!/usr/bin/python3\n'+body)
    path.chmod(0o755)


LOADER = '''import os, socket
from pathlib import Path
root = Path(__file__).parent.parent
(root/'loader.pid').write_text(str(os.getpid()))
with socket.socket() as server:
    server.setsockopt(socket.SOL_SOCKET,socket.SO_REUSEADDR,1)
    server.bind(('127.0.0.1',9634)); server.listen(1)
    while True:
        with server.accept()[0] as conn:
            conn.sendall(b'PHASE3_ACK prepared a=0000000000000000 b=0000000000000000\\n')
            assert conn.recv(1) == b'K'
            conn.sendall(b'PHASE3_ACK ring off=0000000000000000 len=0001 ff\\n')
            assert conn.recv(1) == b'K'
            conn.sendall(f'PHASE3_RESULT status=0 pid={os.getpid()} last=terminal\\n'.encode())
'''
DISCOVERY_LOADER = '''import os, socket, time
from pathlib import Path
root = Path(__file__).parent.parent
attempts = root/'loader-attempts'
with attempts.open('a') as f: f.write(f'{os.getpid()}\\n')
count = len(attempts.read_text().splitlines())
mode = (root/'discovery-mode').read_text()
status = 72 if mode == 'status72' else 61 if mode == 'fini-wait' else 75 if mode == 'locked' else 71
if count > 1 and mode not in ('status72','fini-wait'):
    assert count == 2
    pid = (root/'discover.pid').read_text()
    cmdline = Path(f'/proc/{pid}/cmdline')
    try:
        assert not cmdline.read_bytes(), 'loader retried while discover.elf was running'
    except FileNotFoundError:
        pass
    if mode == 'success':
        assert (root/'core/fw/current.json').is_file()
        status = 0
with socket.socket() as server:
    server.setsockopt(socket.SOL_SOCKET,socket.SO_REUSEADDR,1)
    server.bind(('127.0.0.1',9634)); server.listen(1)
    with server.accept()[0] as conn:
        if mode == 'fini-wait':
            # the previous session's core answers FINI with EBUSY: the loader waits, calls again, and gives up after the last call
            conn.sendall(b'PHASE3_ACK reinit-fini-wait a=0000000000000001 b=0000000000000008\\n')
            assert conn.recv(1) == b'K'
            until = time.monotonic()+5
            while not (root/'wait-seen').exists() and time.monotonic() < until: time.sleep(.02)
            conn.sendall(b'PHASE3_ACK reinit-fini-gave-up a=0000000000000008 b=0000000000000000\\n')
            assert conn.recv(1) == b'K'
        conn.sendall(f'PHASE3_RESULT status={status} pid={os.getpid()} last=terminal\\n'.encode())
'''
DISCOVER = '''import json, os, signal, time
from pathlib import Path
root = Path(__file__).parent.parent
with (root/'discover.pid').open('x') as f: f.write(str(os.getpid()))
mode = (root/'discovery-mode').read_text()
cache = root/'core/fw/current.json'
def publish(path, data):
    tmp = path.with_name(path.name + '.tmp.1')
    tmp.write_text(json.dumps(data))
    tmp.replace(path)
if mode == 'timeout':
    signal.pause()
elif mode != 'stale':
    state = dict(unverified='discovered', failed='failed:verify:reference').get(mode,'verified')
    report = dict(unverified='reference not verified', failed='reference mismatch').get(mode,'reference verified')
    publish(cache, dict(state=state, report=report))
    publish(root/'core/fw/last-run.json', dict(schema=1, finished_unix=int(time.time()), pid=os.getpid(),
            exit=1 if mode == 'failed' else 0, key='00', entry=str(cache), state=state, error=None))
    if mode == 'success': time.sleep(.2)
'''

COMPOSITOR = '''import json, os, signal, socket, time
from pathlib import Path
s = dict(line.split('=',1) for line in Path(os.environ['PS5WL_SESSION_CONFIG']).read_text().splitlines())
assert s['root.fstype']=='ext4'
assert not [k for k in s if k.startswith(('ram.','vram.','gpu.region'))]   # one memory pool: the launcher sends nothing about memory
assert s['sock.dir']==os.environ['PS5WL_RUNTIME_DIR'] and 'PS5WL_SSH_FORWARD' not in os.environ
def stop(sig, frame):
    reason = 'forced' if sig == signal.SIGUSR1 else 'shutdown'
    Path(s['result.path']).write_text(json.dumps({'last_session':dict(clean=True,halt_errno=0,reason=reason)}))
    raise SystemExit(0)
for sig in [signal.SIGTERM,signal.SIGUSR1]: signal.signal(sig,stop)
marker = Path(s['result.path']).with_name('ready')
marker.with_name('session-cpus').write_text(os.environ['PS5WL_CPUS'])
assert 'PS5WL_MESA_CACHE_NAME' not in os.environ
assert 'PS5WL_FAILED_UNIT_DIAG' not in os.environ
with socket.socket() as logs:
    logs.setsockopt(socket.SOL_SOCKET,socket.SO_REUSEADDR,1)
    logs.bind(('127.0.0.1',9530)); logs.listen(1)
    marker.with_name('frontend-loading').touch()
    with logs.accept()[0] as manager:
        while not marker.exists(): time.sleep(.01)
        # Ready is what the result file says; the log stream may have dropped the line that says so.
        Path(s['result.path']).write_text('{"ready":true}\\n')
        manager.sendall(b'[123 ms] ps5wl-compositor: fixture booted\\n')
        while True: signal.pause()
'''


def relay_connect(addr):
    deadline = time.monotonic()+2
    while True:
        try:
            return socket.create_connection((addr, RELAY), timeout=2)
        except ConnectionRefusedError:
            if time.monotonic() >= deadline: raise
            time.sleep(.02)


def expect_loopback_only(lan):
    with relay_connect(LOCAL), socket.socket() as probe:
        probe.settimeout(1)
        assert probe.connect_ex((lan, RELAY)) != 0


def connect_pc_while_waiting(root, lan, port, status):
    deadline = time.monotonic()+2
    while status()['phase'] == 'linux' and time.monotonic()<deadline: time.sleep(.02)
    assert status()['phase'] == 'collector'
    assert json.loads((root/'run/boot.json').read_text())['step'] == 1
    sock, stream, reply, _ = ws(lan,port,'/ws/logs?token='+(root/'token').read_text())
    with sock, stream, relay_connect(LOCAL) as local, local.makefile('rb') as lines:
        assert b'101' in reply
        assert b'InnerOS manager listening' in lines.readline()
        assert status()['phase'] == 'collector'
        assert json.loads((root/'run/boot.json').read_text())['step'] == 1
    return relay_connect(lan)


def install_fixture(root, ident):
    dirpath = root/'disks'/ident
    dirpath.mkdir(); (dirpath/'root.img').write_bytes(b'host-image')
    (root/f'configs/{ident}.yaml').write_text(json.dumps(dict(schema=1,id=ident,name=ident,
      distro=dict(profile='debian',release=None,packages=[]),hostname='demo',timezone='Etc/UTC',
      user=dict(name='inneros',admin=True,ssh_authorized_keys=[]),
      storage=dict(location='internal',dir=str(dirpath),disk_gib=24),
      memory=dict(system_ram_gib=5,vram_mib=4096),boot=dict(extra_cmdline='',root_part=0,root_opts=''),
      network=dict(ssh_forward=True),dashboard=dict(title_id='INOS10000'))))
    (root/f'state/{ident}.json').write_text('{"state":"complete"}')
    (root/'core/lkl-core-ps5.blob').write_bytes(struct.pack('<8sHHI80x32s',b'PS5BLB1',1,1,128,bytes(range(32))))


def end_to_end(exe, root):
    with socket.socket() as s:
        s.bind((LOCAL, 0)); port = s.getsockname()[1]
    (root/'manager.yaml').write_text(json.dumps(dict(config(root,port),swap_gib=1)))
    with (root/'swap.img').open('wb') as f: f.truncate(1 << 30)
    script(root/'bin/loader.elf',LOADER)
    script(root/'bin/discover.elf', "from pathlib import Path\nPath(__file__).with_suffix('.ran').touch()\n")
    script(root/'native/bin/ps5wl-compositor.elf',COMPOSITOR)
    proc = subprocess.Popen([exe,'--root',str(root)],stderr=subprocess.PIPE)
    try:
        wait_port(port,proc)
        lan = lan_addr()
        expect_loopback_only(lan)
        for ident in ('demo','other'):
            install_fixture(root,ident)
        post = lambda p, body={}: request(LOCAL,port,'/api/'+p,'POST',body,**HEAD)[0]
        status = lambda: json.loads(request(LOCAL,port,'/api/status')[2])
        edit = dict(name='demo',extra_cmdline='')
        edit_path = 'installs/demo/edit'
        for invalid in (None, 1, '1 1 0', '0 1 0\0extra', '0 0 0 3'):
            assert post(edit_path,dict(edit,venus_profile=invalid)) == 409
        assert post(edit_path,dict(edit,venus_profile=' 0\t0 00 01 ')) == 204
        demo_config = root/'configs/demo.yaml'
        assert json.loads(demo_config.read_text())['venus_profile'] == '0 0 0 1'
        (root/'installer').mkdir(exist_ok=True)
        (root/'installer/profiles.json').write_text(json.dumps({'profiles':{
            json.loads(demo_config.read_text())['distro']['profile']:{'autologin_config':'/etc/gdm3/custom.conf'}}}))
        assert post(edit_path,dict(edit,autologin=True)) == 204
        assert post(edit_path,edit) == 204
        profile = root/'venus-profile'
        profile.write_text('0 1 0\n')
        first_pid = None
        for i, ident, op, reason, message in [(1,'demo','shutdown','shutdown','Last session shut down'),
                                              (2,'other','force','forced','Last session was force-stopped'),
                                              (3,'demo','shutdown','shutdown','Last session shut down')]:
            ready = root/'run/ready'; ready.unlink(missing_ok=True)
            frontend = root/'run/frontend-loading'; frontend.unlink(missing_ok=True)
            assert post('run/'+ident, {'dashboard': i == 2}) == 202
            code, _, response = request(LOCAL,port,'/api/run/demo','POST',{},**HEAD)
            assert code == 409 and b'session already running' in response, (code, response)
            assert post('upgrade') == 409
            assert post('settings/swap', {'swap_gib':0 if i < 3 else 1}) == 409
            pc = None  # the PC collector relay on 9634 is exercised on the PS5
            stop = time.monotonic()+3
            while not frontend.exists() and time.monotonic()<stop: time.sleep(.02)
            assert frontend.exists() and status()['phase'] == 'frontend', status()
            if i == 1:
                assert profile.read_bytes() == b'0 0 0 1\n'
                assert profile.stat().st_mode & 0o777 == 0o644
            elif i == 3:
                assert profile.read_bytes() == b'64 1 0\n'
            else:
                assert not profile.exists()
            assert (root/'run/session-cpus').read_text() == ('all' if i == 2 else 'game')
            recipe = (root/'run/session.conf').read_text()
            assert f'disk.0={root}/disks/{ident}/root.img:grow\n' in recipe
            # 1 sends the change and shuts down cleanly; 3 finds it applied
            assert ('systemd.unit-dropin.display-manager.service:' in recipe) is (i == 1)
            assert (f'disk.1={root}/swap.img:swap\n' in recipe) == (i < 3)
            ready.touch()
            while status()['phase'] != 'ready' and time.monotonic()<stop: time.sleep(.02)
            assert status()['phase'] == 'ready', status()
            if pc:
                with pc.makefile('rb') as logs:
                    received = []
                    while b'fixture booted' not in b''.join(received):
                        line = logs.readline()
                        assert line, received
                        received.append(line)
                    assert any(b'loader: PHASE3_ACK prepared a=' in line for line in received), received
                    assert any(b'loader: PHASE3_RESULT status=0 pid=' in line for line in received), received
                    assert post('settings', {'bind':'0.0.0.0','wait_for_pc_collector':False,'cpus':'game'}) == 204
                    logs.read()  # the PC connection is closed (EOF, not a timeout)
                pc.close()
                expect_loopback_only(lan)
            if i == 2:
                assert post('settings', {'bind':'0.0.0.0','wait_for_pc_collector':False,'cpus':'game'}) == 204
            if i == 1:
                assert post('settings', {'bind':'0.0.0.0','wait_for_pc_collector':False,'cpus':'all'}) == 204
            assert post(op) == 202
            while status()['busy'] and time.monotonic()<stop: time.sleep(.04)
            assert not status()['busy'], status()
            assert status()['message'] == message and status()['phase'] == 'idle'
            saved = json.loads((root/f'state/{ident}.json').read_text())
            assert saved['last_session']['reason'] == reason and saved.get('autologin', False) is (ident == 'demo')
            record = json.loads((root/'run/boot.json').read_text())
            assert record['step'] == i and not record['incomplete']
            log = ring_log(port)
            assert 'PHASE3_ACK prepared a=' in log
            assert 'PHASE3_RESULT status=0 pid=' in log
            assert not (root/'logs/manager.log').exists()
            assert not list((root/'logs').glob('loader-*.log'))
            if i == 1: first_pid = record['loader_pid']
            assert first_pid == record['loader_pid']
            if i == 2:
                assert post('settings/swap', {'swap_gib':0}) == 204
                assert post(edit_path,dict(edit,venus_profile='0 0 0 0')) == 204
                assert 'venus_profile' not in json.loads(demo_config.read_text())
                assert post(edit_path,dict(edit,venus_profile=' 064\t1 00 0 ')) == 204
        assert not (root/'bin/discover.ran').exists()
        assert post('upgrade') == 202 and proc.wait(timeout=2) == 0
        identity = root/'run/sock/loader.identity'
        record = identity.read_bytes()
        (root/'run/frontend-loading').unlink()
        proc = subprocess.Popen([exe,'--root',str(root)],stderr=subprocess.PIPE)
        wait_port(port,proc)
        for failure in ('missing', 'replaced'):
            if failure == 'missing':
                identity.unlink()
            else:
                identity.write_bytes(record)
                replacement = root/'bin/loader.new'
                script(replacement, LOADER + '\n# new bundle\n')
                replacement.replace(root/'bin/loader.elf')
            before = int((root/'loader.pid').read_text())
            assert post('run/demo') == 202
            stop = time.monotonic()+4
            while not (root/'run/frontend-loading').exists() and time.monotonic()<stop: time.sleep(.02)
            taken = json.loads((root/'run/boot.json').read_text())
            assert taken['loader_pid'] == int((root/'loader.pid').read_text()) != before and not taken['incomplete'], (taken, status())
            assert 'Replacing the running loader' in ring_log(port)
            assert post('kill') == 202
            while status()['busy'] and time.monotonic()<stop: time.sleep(.04)
            assert not status()['busy'], status()
            (root/'run/frontend-loading').unlink()
            record = identity.read_bytes()
        assert post('upgrade') == 202 and proc.wait(timeout=2) == 0
    finally:
        if proc.poll() is None:
            proc.kill(); proc.wait()
        pidfile = root/'loader.pid'
        if pidfile.exists(): os.kill(int(pidfile.read_text()),signal.SIGTERM)


def restarted_manager_with_live_compositor(exe, root):
    root.mkdir()
    with socket.socket() as s:
        s.bind((LOCAL, 0)); port = s.getsockname()[1]
    (root/'manager.yaml').write_text(json.dumps(config(root,port)))
    compositor = root/'native/bin/ps5wl-compositor.elf'
    script(compositor, """import signal
from pathlib import Path
Path(__file__).parents[2].joinpath('compositor-ready').touch()
signal.pause()
""")
    live = subprocess.Popen([str(compositor)])
    proc = None
    try:
        ready = root/'compositor-ready'
        deadline = time.monotonic()+2
        while not ready.exists() and time.monotonic()<deadline: time.sleep(.01)
        assert ready.exists() and live.poll() is None
        proc = subprocess.Popen([exe,'--root',str(root)],stderr=subprocess.PIPE)
        wait_port(port,proc)
        install_fixture(root,'demo')
        assert not json.loads(request(LOCAL,port,'/api/status')[2])['busy']
        code, _, response = request(LOCAL,port,'/api/run/demo','POST',{},**HEAD)
        assert code == 409 and b'session already running' in response, (code, response)
        assert not (root/'run/boot.json').exists()
        assert not (root/'core/session.cfg').exists()  # never requested a loader re-arm
        assert live.poll() is None
    finally:
        if proc is not None and proc.poll() is None:
            proc.kill(); proc.wait()
        live.terminate(); live.wait(timeout=2)


def discovery_session(exe, root, mode):
    root.mkdir()
    with socket.socket() as s:
        s.bind((LOCAL, 0)); port = s.getsockname()[1]
    (root/'manager.yaml').write_text(json.dumps(config(root,port)))
    (root/'discovery-mode').write_text(mode)
    script(root/'bin/loader.elf',DISCOVERY_LOADER)
    script(root/'bin/discover.elf',DISCOVER)
    script(root/'native/bin/ps5wl-compositor.elf',COMPOSITOR)
    proc = subprocess.Popen([exe,'--root',str(root)],stderr=subprocess.PIPE)
    try:
        wait_port(port,proc)
        install_fixture(root,'demo')
        cache = root/'core/fw'
        cache.mkdir()
        if mode != 'success':
            # A record from an earlier run must not count as proof for this one.
            (cache/'last-run.json').write_text(json.dumps(dict(schema=1, finished_unix=1, pid=1, exit=0, key='00',
                                                               entry=None, state='verified', error=None)))
        post = lambda p: request(LOCAL,port,'/api/'+p,'POST',{},**HEAD)[0]
        status = lambda: json.loads(request(LOCAL,port,'/api/status')[2])
        frontend = root/'run/frontend-loading'
        assert post('run/demo') == 202
        deadline = time.monotonic()+3
        if mode == 'fini-wait':
            waiting = 'Waiting for the previous Linux session to finish stopping (check 2 of 8)…'
            while status()['message'] != waiting and time.monotonic() < deadline: time.sleep(.02)
            assert status()['busy'] and status()['message'] == waiting, status()
            (root/'wait-seen').touch()
        while status()['busy'] and not frontend.exists() and time.monotonic() < deadline: time.sleep(.02)
        record = json.loads((root/'run/boot.json').read_text())
        count = 2 if mode in ('success','persistent','unverified','status72','fini-wait') else 1
        assert record['step'] == count
        attempts = (root/'loader-attempts').read_text().splitlines()
        assert len(attempts) == count and len(set(attempts)) == count
        log = ring_log(port)
        if mode == 'fini-wait':
            assert not (root/'discover.pid').exists()
            assert status()['message'] == ("The last Linux session didn't shut down cleanly, and InnerOS couldn't start a new one next to it. "
                                           'Try again. (61)'), status()
            assert 'Trying again with a new loader' in log
            assert 'Loader step 1 returned status 61' in log and 'reinit-fini-gave-up' in log, log
            assert not frontend.exists() and not status()['busy'] and record['incomplete'], status()
            return
        if mode == 'locked':       # the user ordered this stop: one try, no compositor, and the advice
            assert 'Loader step 1 returned status 75' in log and 'Trying again with a new loader' not in log, log
            assert status()['message'] == "The PS5's kernel is still protected. Run the jailbreak with its kernel unlock and rest mode step, then start Linux. (75)", status()
            assert not frontend.exists() and not status()['busy'] and record['incomplete'], status()
            return
        if mode == 'status72':
            assert not (root/'discover.pid').exists() and 'Starting discover.elf' not in log
            assert status()['message'] == "Linux couldn't be started. Try again. (72)"
            assert not frontend.exists() and not status()['busy'] and record['incomplete'], status()
            assert post('upgrade') == 202 and proc.wait(timeout=2) == 0
            return
        assert (root/'discover.pid').exists()
        assert 'Loader step 1 returned status 71' in log
        assert 'Starting discover.elf to find the firmware table' in log
        assert ('discover.elf finished; retrying the loader' in log) == (count == 2)
        assert 'PHASE3_RESULT status=71' in log
        if mode == 'success':
            assert frontend.exists() and status()['phase'] == 'frontend', status()
            assert not record['incomplete'] and record['loader_pid'] == int(attempts[1])
            assert 'PHASE3_RESULT status=0' in ring_log(port)
            (root/'run/ready').touch()
            while status()['phase'] != 'ready' and time.monotonic() < deadline: time.sleep(.02)
            assert status()['phase'] == 'ready', status()
            assert post('shutdown') == 202
            while status()['busy'] and time.monotonic() < deadline: time.sleep(.02)
            assert status()['message'] == 'Last session shut down', status()
        else:
            assert not frontend.exists() and not status()['busy'] and record['incomplete'], status()
            if mode == 'timeout':
                assert status()['message'] == 'Starting Linux took too long. Try again. (20)' and 'Timed out waiting for discover.elf to exit' in log
            elif mode in ('persistent','unverified'):
                assert status()['message'].endswith('(71)')
                state = 'verified' if mode == 'persistent' else 'discovered'
                assert f'discover.elf exit=0 state={state}' in log, log
            elif mode == 'stale':
                assert status()['message'] == "InnerOS couldn't work out how to run on this PS5's firmware. Try again. If that doesn't help, install the latest InnerOS. (71)" and 'discover.elf did not run or did not finish' in log
                assert 'discover.elf exit=0 state=verified error=none entry=none' in log
            else:
                assert status()['message'] == "InnerOS couldn't work out how to run on this PS5's firmware. Try again. If that doesn't help, install the latest InnerOS. (71)" and 'discover.elf found no usable firmware table' in log
                assert 'discover.elf exit=1 state=failed:verify:reference' in log and 'report=reference mismatch' in log
            if count == 2:
                assert ring_log(port).count('PHASE3_RESULT status=71') >= 2
        assert post('upgrade') == 202 and proc.wait(timeout=2) == 0
    finally:
        if proc.poll() is None:
            proc.kill(); proc.wait()
        pidfile = root/'discover.pid'
        if mode == 'timeout' and pidfile.exists(): os.kill(int(pidfile.read_text()),signal.SIGTERM)


if __name__ == '__main__':
    exe, helper, kernel = sys.argv[1:]
    kernel = Path(kernel)
    subprocess.run([helper],check=True)
    with tempfile.TemporaryDirectory(prefix='inos-') as tmp:
        root = Path(tmp)
        blob = root/'test.blob'; requestfile = root/'session.cfg'
        blob.write_bytes(struct.pack('<8sHHI80x32s',b'PS5BLB1',1,1,128,bytes(range(32))))
        subprocess.run([helper,'request',str(blob),str(requestfile)],check=True)
        if (kernel/'ps5/loader_session.py').is_file():
            sys.path.insert(0,str(kernel/'ps5')); from loader_session import parse
            decoded = parse(requestfile.read_text())
            assert decoded['digest'] == bytes(range(32)).hex() and decoded['stage'] == '2' and decoded['prepare'] == '1'
        else:
            assert requestfile.read_text() == 'mode=core stage=2 prepare=1 digest='+bytes(range(32)).hex()+'\n'
        a = recorded(kernel,'20261119T155112321106Z-loader-loop3',0)
        replay(helper,root,'success',a,'0 94')
        b = recorded(kernel,'20261120T032136031011Z-loader-core3-c1',52)
        replay(helper,root,'nonzero',b,'52 95' if b[-1].split(b' pid=')[1].startswith(b'95 ') else '52 94')
        replay(helper,root,'silence',a[:1],'Loader silence timeout')
        end_to_end(exe,root)
        restarted_manager_with_live_compositor(exe,root/'restart-live')
        for mode in ('success','persistent','timeout','stale','unverified','failed','status72','fini-wait','locked'):
            discovery_session(exe,root/mode,mode)
