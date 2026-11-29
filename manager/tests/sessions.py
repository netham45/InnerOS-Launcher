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
from server import config, request, wait_port

LOCAL = '127.0.0.1'
HEAD = {'X-InnerOS':'1'}
MARKER = b'PHASE3_ACK test a=0000000000000000 b=0000000000000001\n'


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
                    with path.open('rb') as log:
                        log.seek(max(0, path.stat().st_size - len(line) - 40))
                        assert log.read().endswith(line)  # line durable before ACK
            out, _ = p.communicate(timeout=2)
        assert out.decode().strip() == terminal and p.returncode == (name == 'silence'), out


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
            conn.sendall(f'PHASE3_RESULT status=0 pid={os.getpid()} last=terminal\\n'.encode())
'''
COMPOSITOR = '''import json, os, signal, socket, time
from pathlib import Path
s = dict(line.split('=',1) for line in Path(os.environ['PS5WL_SESSION_CONFIG']).read_text().splitlines())
assert s['root.fstype']=='ext4' and s['ram.donate_mib']=='5120'
assert s['sock.dir']==os.environ['PS5WL_RUNTIME_DIR'] and os.environ['PS5WL_SSH_FORWARD']=='1'
def stop(sig, frame):
    reason = 'forced' if sig == signal.SIGUSR1 else 'shutdown'
    Path(s['result.path']).write_text(json.dumps({'last_session':dict(clean=True,halt_errno=0,reason=reason)}))
    raise SystemExit(0)
for sig in [signal.SIGTERM,signal.SIGUSR1]: signal.signal(sig,stop)
marker = Path(s['result.path']).with_name('ready')
marker.with_name('session-cpus').write_text(os.environ['PS5WL_CPUS'])
with socket.socket() as logs:
    logs.setsockopt(socket.SOL_SOCKET,socket.SO_REUSEADDR,1)
    logs.bind(('127.0.0.1',9530)); logs.listen(1)
    marker.with_name('frontend-loading').touch()
    with logs.accept()[0] as manager:
        while not marker.exists(): time.sleep(.01)
        manager.sendall(b'[123 ms] ps5wl-compositor: [compositor/src/session.c:368] session: guest booted (fixture)\\n')
        while True: signal.pause()
'''


def end_to_end(exe, root):
    with socket.socket() as s:
        s.bind((LOCAL, 0)); port = s.getsockname()[1]
    (root/'manager.yaml').write_text(json.dumps(dict(config(root,port),swap_gib=1)))
    with (root/'swap.img').open('wb') as f: f.truncate(1 << 30)
    script(root/'bin/loader.elf',LOADER)
    script(root/'native/bin/ps5wl-compositor.elf',COMPOSITOR)
    proc = subprocess.Popen([exe,'--root',str(root)],stderr=subprocess.PIPE)
    try:
        wait_port(port,proc)
        for ident in ('demo','other'):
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
        post = lambda p, body={}: request(LOCAL,port,'/api/'+p,'POST',body,**HEAD)[0]
        status = lambda: json.loads(request(LOCAL,port,'/api/status')[2])
        first_pid = None
        for i, ident, op, reason, message in [(1,'demo','shutdown','shutdown','Last session shut down'),
                                              (2,'other','force','forced','Last session was force-stopped'),
                                              (3,'demo','shutdown','shutdown','Last session shut down')]:
            ready = root/'run/ready'; ready.unlink(missing_ok=True)
            frontend = root/'run/frontend-loading'; frontend.unlink(missing_ok=True)
            assert post('run/'+ident, {'dashboard': i == 2}) == 202
            assert post('run/demo') == 409 and post('upgrade') == 409
            assert post('settings/swap', {'swap_gib':0 if i < 3 else 1}) == 409
            stop = time.monotonic()+3
            while not frontend.exists() and time.monotonic()<stop: time.sleep(.02)
            assert frontend.exists() and status()['phase'] == 'frontend', status()
            assert (root/'run/session-cpus').read_text() == ('all' if i == 2 else 'game')
            recipe = (root/'run/session.conf').read_text()
            assert f'disk.0={root}/disks/{ident}/root.img:grow\n' in recipe
            assert (f'disk.1={root}/swap.img:swap\n' in recipe) == (i < 3)
            ready.touch()
            while status()['phase'] != 'ready' and time.monotonic()<stop: time.sleep(.02)
            assert status()['phase'] == 'ready', status()
            if i < 3:
                assert post('settings', {'bind':'0.0.0.0','wait':False,'cpus':'all' if i == 1 else 'game'}) == 204
            assert post(op) == 202
            while status()['busy'] and time.monotonic()<stop: time.sleep(.04)
            assert not status()['busy'], status()
            assert status()['message'] == message and status()['phase'] == 'idle'
            assert json.loads((root/f'state/{ident}.json').read_text())['last_session']['reason'] == reason
            record = json.loads((root/'run/boot.json').read_text())
            assert record['step'] == i and not record['incomplete']
            if i == 1: first_pid = record['loader_pid']
            assert first_pid == record['loader_pid']
            if i == 2: assert post('settings/swap', {'swap_gib':0}) == 204
        assert post('upgrade') == 202 and proc.wait(timeout=2) == 0
    finally:
        if proc.poll() is None:
            proc.kill(); proc.wait()
        pidfile = root/'loader.pid'
        if pidfile.exists(): os.kill(int(pidfile.read_text()),signal.SIGTERM)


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
