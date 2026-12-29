# SPDX-License-Identifier: GPL-3.0-or-later
"""Pinned apps: the list and the icons from a real ext4 disk, the pins and their tiles, and what happens when a tile is pressed. Linux is a stand-in here
that answers the helper's calls: the helper itself needs a desktop."""
import json
import os
import socket
import struct
import subprocess
import sys
import tempfile
import time
import urllib.parse
import zlib
from pathlib import Path

from server import config, request, wait_port
from sessions import HEAD, LOADER, LOCAL, install_fixture, script

SVG = '<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 8 8"><rect width="8" height="8"/></svg>'
PNG = b'\x89PNG\r\n\x1a\n' + bytes(range(256)) * 1200           # several blocks
JPG = b'\xff\xd8\xff\xe0' + b'cover' * 9

COMPOSITOR = '''import json, os, signal, socket, struct, sys, threading, time
from pathlib import Path
s = dict(line.split('=',1) for line in Path(os.environ['PS5WL_SESSION_CONFIG']).read_text().splitlines())
run = Path(s['result.path']).parent
def stop(sig, frame):
    Path(s['result.path']).write_text(json.dumps({'last_session':dict(clean=True,halt_errno=0,reason='shutdown')}))
    os._exit(0)
signal.signal(signal.SIGTERM,stop)
def said(name, default): return int((run/name).read_text()) if (run/name).exists() else default
def guest():
    at = s['sock.dir']+'/guest-run'
    Path(at).unlink(missing_ok=True)
    with socket.socket(socket.AF_UNIX) as server:
        server.bind(at); server.listen(4)
        while True:
            with server.accept()[0] as conn, conn.makefile('rb') as f:
                size, count = struct.unpack('=II',f.read(8))
                argv = f.read(size).decode().split('\\0')
                assert argv.pop() == '' and len(argv) == count
                path, c, helper, me, mode, kind, app, name, tag, seen = argv
                assert (path, c, me) == ('/bin/sh','-c','inneros-pin') and helper.startswith('# SPDX')
                time.sleep(.05)
                if mode == 'wait': code = 0 if (run/'desktop').exists() else 10
                elif mode == 'start':
                    with (run/'started').open('a') as log: log.write(json.dumps([kind,app,name] + ([seen] if seen != '0' else []))+'\\n')
                    code = said('start-code',0)
                elif (run/'steam-waits').exists(): code = 12
                else: code = 10 if seen == '0' else 11 if (run/'quit').exists() else 12
                try: conn.sendall(struct.pack('=ii',0,code << 8))
                except OSError: pass
threading.Thread(target=guest,daemon=True).start()
with socket.socket() as logs:
    logs.setsockopt(socket.SOL_SOCKET,socket.SO_REUSEADDR,1)
    logs.bind(('127.0.0.1',9530)); logs.listen(1)
    with logs.accept()[0]:
        Path(s['result.path']).write_text('{"ready":true}\\n')
        while True: time.sleep(1)
'''


def entry(name, icon='', **more):
    lines = [f'{key}={value}' for key, value in dict({'Type': 'Application', 'Name': name, 'Icon': icon, 'Exec': 'true %U'}, **more).items()]
    return '\n'.join(['# a comment', '[Desktop Entry]', *lines, '', '[Desktop Action other]', 'Name=Wrong', 'Icon=wrong']) + '\n'


def write(tree, path, data):
    at = tree / path.lstrip('/')
    at.parent.mkdir(parents=True, exist_ok=True)
    at.write_bytes(data if isinstance(data, bytes) else data.encode())


def link(tree, path, target):
    at = tree / path.lstrip('/')
    at.parent.mkdir(parents=True, exist_ok=True)
    at.symlink_to(target)


def deployments(tree, started, other, rolled_back):
    """What OSTree leaves on a disk after an update: the deployment that starts and the one before it."""
    write(tree, f'{other}/usr/share/applications/other.desktop', entry('Another deployment'))
    link(tree, '/boot/loader', 'loader.1')
    link(tree, '/ostree/boot.1', 'boot.1.1')
    order = [other, started] if not rolled_back else [started, other]
    for n, (version, root) in enumerate(zip((9, 10), order), 1):
        write(tree, f'/boot/loader.1/entries/ostree-{n}.conf',
              f'title Bazzite\nversion {version}\noptions root=UUID=0 rw ostree=/ostree/boot.1/os/{n}f/0 quiet\nlinux /boot/ostree/os/vmlinuz\n')
        link(tree, f'/ostree/boot.1.1/os/{n}f/0', '../../..' + root.removeprefix('/ostree'))
    if rolled_back:
        write(tree, '/boot/loader/loader.conf', 'timeout 1\ndefault ostree-1*\n')


def stripe(image, layout):
    """root.img as the part files the manager makes on the PS5."""
    size, unit = layout['bytes'], layout['stripe']
    count = max(8, -(-size // layout['part']))
    folder = image.parent / 'root/set-0'
    folder.mkdir(parents=True)
    parts = [(folder / f'part-{n}.img').open('wb') for n in range(count)]
    for n, part in enumerate(parts): part.truncate((size//unit//count + (n < size//unit % count))*unit)
    with image.open('rb') as f:
        at = 0
        while True:
            try: at = os.lseek(f.fileno(), at, os.SEEK_DATA) // unit
            except OSError: break
            f.seek(at*unit)
            parts[at % count].seek(at//count*unit)
            parts[at % count].write(f.read(unit))
            at = (at+1)*unit
    for part in parts: part.close()
    image.unlink()


def make_disk(image, tree, prefix=''):
    """The programs of a small system. prefix: where its root is on the disk."""
    var = tree / 'ostree/deploy/os/var' if prefix else tree / 'var'
    root = tree / prefix.lstrip('/')
    home = 'home/ann' if not prefix else 'ostree/deploy/os/var/home/ann'
    write(root, '/usr/share/applications/org.kde.kate.desktop', entry('Kate', 'kate'))
    write(root, '/usr/share/icons/hicolor/scalable/apps/kate.svg', SVG)
    write(root, '/usr/share/icons/hicolor/48x48/apps/kate.png', PNG)
    write(root, '/usr/share/applications/hidden.desktop', entry('Hidden', NoDisplay='true'))
    write(root, '/usr/share/applications/link.desktop', entry('Link', Type='Link'))
    write(root, '/usr/share/applications/gone.desktop', entry('Removed by Ann'))
    write(tree, home + '/.local/share/applications/gone.desktop', entry('Removed by Ann', Hidden='true'))
    write(tree, home + '/.local/share/applications/wine/Programs/A $b.desktop', entry('Notepad\\sPlus é\x07', '/home/ann/note pad.png'))
    write(tree, home + '/note pad.png', PNG)
    # A Flatpak's exported files are links through "current" and "active".
    flatpak = '/lib/flatpak/app/org.x.Calc'
    write(var, f'{flatpak}/x86_64/stable/0a/export/share/applications/org.x.Calc.desktop', entry('Calculator', 'org.x.Calc'))
    write(var, f'{flatpak}/x86_64/stable/0a/export/share/icons/hicolor/256x256/apps/org.x.Calc.png', PNG)
    link(var, f'{flatpak}/current', 'x86_64/stable')
    link(var, f'{flatpak}/x86_64/stable/active', '0a')
    link(var, '/lib/flatpak/exports/share/applications/org.x.Calc.desktop', '../../../app/org.x.Calc/current/active/export/share/applications/org.x.Calc.desktop')
    link(var, '/lib/flatpak/exports/share/icons/hicolor/256x256/apps/org.x.Calc.png',
         '../../../../../../app/org.x.Calc/current/active/export/share/icons/hicolor/256x256/apps/org.x.Calc.png')
    steam = home + '/.local/share/Steam'
    write(tree, f'{steam}/steamapps/libraryfolders.vdf',
          '"libraryfolders"\n{\n\t"0"\n\t{\n\t\t"path"\t\t"/home/ann/.local/share/Steam"\n\t}\n\t"1"\n\t{\n\t\t"path"\t\t"/home/ann/games \\"two\\""\n\t}\n'
          '\t"2"\n\t{\n\t\t"path"\t\t"/run/media/away"\n\t}\n}\n')
    game = lambda number, name: f'"AppState"\n{{\n\t"appid"\t\t"{number}"\n\t"name"\t\t"{name}"\n}}\n'
    write(tree, f'{steam}/steamapps/appmanifest_10.acf', game(10, 'Counter'))
    write(tree, f'{steam}/steamapps/appmanifest_1493710.acf', game(1493710, 'Proton Experimental'))
    write(tree, home + '/games "two"/steamapps/appmanifest_750920.acf', game(750920, 'Tomb'))
    write(tree, f'{steam}/appcache/librarycache/750920/0f3c/library_600x900.jpg', JPG)
    if prefix:
        link(root, '/home', 'var/home')
        (root / 'var').mkdir()
    for n in range(900):                    # a folder of several blocks
        write(root, f'/usr/share/applications/many-{n:04}-{"x" * 60}.txt', b'')
    with image.open('wb') as f:
        f.truncate(24 << 30)
    subprocess.run(['mkfs.ext4', '-q', '-F', '-d', tree, image], check=True)


def pixels(png):
    """The picture of an 8-bit RGB PNG, every checksum looked at."""
    assert png[:8] == b'\x89PNG\r\n\x1a\n'
    at, chunks = 8, {}
    while at < len(png):
        size, = struct.unpack('>I', png[at:at+4])
        kind, body = png[at+4:at+8], png[at+8:at+8+size]
        assert struct.unpack('>I', png[at+8+size:at+12+size])[0] == zlib.crc32(kind+body)
        chunks[kind] = body
        at += 12+size
    assert list(chunks) == [b'IHDR', b'IDAT', b'IEND'] and chunks[b'IHDR'] == struct.pack('>IIBBBBB', 512, 512, 8, 2, 0, 0, 0)
    raw, out = zlib.decompress(chunks[b'IDAT']), bytearray()
    for y in range(512):
        row = bytearray(raw[y*1537:(y+1)*1537])
        assert row.pop(0) == 1
        for x in range(3, 1536): row[x] = (row[x] + row[x-3]) & 255
        out += row
    return bytes(out)


def main(exe):
    with tempfile.TemporaryDirectory(prefix='inos-') as tmp:
        root = Path(tmp)
        with socket.socket() as s:
            s.bind((LOCAL, 0)); port = s.getsockname()[1]
        (root/'manager.yaml').write_text(json.dumps(config(root, port)))
        for name in ('configs', 'state', 'disks', 'core', 'assets', 'run'): (root/name).mkdir()
        for name in ('debian', 'bazzite'): (root/f'assets/{name}.png').write_bytes(b'picture of ' + name.encode())
        script(root/'bin/loader.elf', LOADER)
        script(root/'native/bin/ps5wl-compositor.elf', COMPOSITOR)
        for ident in ('demo', 'other', 'updated', 'rolled-back'): install_fixture(root, ident)
        make_disk(root/'disks/demo/root.img', root/'tree')
        # As on a PS5 where Bazzite has been updated twice: the deployment it was installed in (ab.0) is in the state file and no longer on the disk.
        for ident in ('updated', 'rolled-back'):
            tree = root/ident
            deployments(tree, '/ostree/deploy/os/deploy/cd.1', '/ostree/deploy/os/deploy/ab.1', ident == 'rolled-back')
            make_disk(root/f'disks/{ident}/root.img', tree, '/ostree/deploy/os/deploy/cd.1')
            (root/f'state/{ident}.json').write_text(json.dumps(dict(state='complete', boot=dict(
                method='ostree', root='/ostree/deploy/os/deploy/ab.0', var='/ostree/deploy/os/var', options='rw ostree=/ostree/boot.1/os/ab/0'))))
        layout = dict(bytes=24 << 30, stripe=1 << 20, part=2 << 30)
        stripe(root/'disks/updated/root.img', layout)
        path = root/'configs/updated.yaml'
        settings = json.loads(path.read_text())
        settings['storage']['root_sets'] = [layout]
        path.write_text(json.dumps(settings))
        # As on a PS5, where access() refuses every path with EACCES, whether or not the file is there.
        shim = root/'access.so'
        subprocess.run(['cc', '-shared', '-fPIC', '-x', 'c', '-', '-o', shim], check=True, text=True,
                       input='#include <errno.h>\nint access(const char *p, int m) { (void)p; (void)m; errno = EACCES; return -1; }\n')
        proc = subprocess.Popen([exe, '--root', tmp], stderr=subprocess.PIPE, env=dict(os.environ, LD_PRELOAD=str(shim)))
        try:
            wait_port(port, proc)
            check(root, port)
        finally:
            for pid in [int(p.name) for p in Path('/proc').glob('[0-9]*') if tmp.encode() in cmdline(p) and int(p.name) != os.getpid()]: os.kill(pid, 9)
            proc.wait()
    print('pins: PASS')


def cmdline(proc):
    try: return (proc/'cmdline').read_bytes()
    except OSError: return b''


def check(root, port):
    def get(path):
        status, headers, body = request(LOCAL, port, path)
        return status, headers['Content-Type'], body

    def post(path, body=None, rgb=None):
        """(status, answer). A pin's request is a line of JSON with the pixels behind it."""
        import http.client
        c = http.client.HTTPConnection(LOCAL, port, timeout=5)
        c.request('POST', '/api/'+path, json.dumps(body or {}).encode() + (b'\n' if rgb is not None else b'') + (rgb or b''), HEAD)
        r = c.getresponse()
        data = r.read()
        c.close()
        return r.status, json.loads(data) if data else None

    def until(what, test, seconds=8):
        end = time.monotonic()+seconds
        while not test():
            assert time.monotonic() < end, (what, status())
            time.sleep(.03)

    status = lambda: json.loads(get('/api/status')[2])
    pins = lambda ident='demo': json.loads((root/f'configs/{ident}.yaml').read_text()).get('pins')
    started = lambda: [json.loads(line) for line in (root/'run/started').read_text().splitlines()] if (root/'run/started').exists() else []
    shell = lambda: (root/'run/shell').read_text().split() if (root/'run/shell').exists() else []

    # ---- the list, from the disk
    expected = [('Calculator', 'desktop', 'org.x.Calc.desktop', 'Flatpak'), ('Counter', 'steam', '10', 'Steam'), ('Kate', 'desktop', 'org.kde.kate.desktop', 'Linux'),
                ('Notepad Plus é', 'desktop', 'wine/Programs/A $b.desktop', 'Linux'), ('Tomb', 'steam', '750920', 'Steam')]
    icon = lambda ident, kind, app: get(f'/api/installs/{ident}/icon/{kind}/{urllib.parse.quote(app, safe="")}')
    for ident in ('demo', 'updated', 'rolled-back'):
        code, _, body = get(f'/api/installs/{ident}/apps')
        assert code == 200, body
        assert [(a['name'], a['kind'], a['app'], a['source']) for a in json.loads(body)] == expected, body
        assert icon(ident, 'desktop', 'org.kde.kate.desktop') == (200, 'image/svg+xml', SVG.encode())
        assert icon(ident, 'desktop', 'org.x.Calc.desktop') == (200, 'image/png', PNG)
        assert icon(ident, 'desktop', 'wine/Programs/A $b.desktop') == (200, 'image/png', PNG)
        assert icon(ident, 'steam', '750920') == (200, 'image/jpeg', JPG)
        for kind, app in (('steam', '10'), ('desktop', '../../../etc/passwd'), ('desktop', 'none.desktop'), ('other', '10')):
            assert icon(ident, kind, app)[0] == 404
    # A disk that can't be read is not a program without an icon: the page would give the tile another picture.
    image = root/'disks/rolled-back/root.img'
    image.rename(image.with_suffix('.away'))
    assert icon('rolled-back', 'desktop', 'org.kde.kate.desktop')[0] == 409
    image.with_suffix('.away').rename(image)
    code, _, body = get('/api/installs/other/apps')         # its disk holds nothing readable
    assert code == 409 and b'disk' in body

    # ---- a pin and its tile
    kate = dict(kind='desktop', app='org.kde.kate.desktop', name='Kate “2”', on_quit='dashboard')
    rgb = bytes((x*y+c*40) & 255 for y in range(512) for x in range(512) for c in range(3))
    for bad in (dict(kate, app='../x.desktop'), dict(kate, app='.x.desktop'), dict(kate, app='x'), dict(kate, kind='shell'), dict(kate, name=''), dict(kate, name='a\nb'),
                dict(kate, on_quit='maybe'), dict(kate, kind='steam'), dict(kate, kind='steam', app='1;2'), {}):
        assert post('installs/demo/pins', bad, b'')[0] == 409, bad
    assert post('installs/demo/pins', kate, rgb[:-1])[0] == 400 and pins() is None and not (root/'app').exists()
    assert post('installs/demo/pins', kate, rgb) == (201, {'title_id': 'INOS20000'})
    assert pins() == [dict(kate, title_id='INOS20000')]
    tile = root/'app/INOS20000/sce_sys'
    param = json.loads((tile/'param.json').read_text())
    assert param['titleId'] == 'INOS20000' and param['deeplinkUri'] == f'http://127.0.0.1:{port}/app/INOS20000'
    assert param['localizedParameters']['en-US']['titleName'] == 'Kate “2”'
    assert pixels((tile/'icon0.png').read_bytes()) == rgb and get('/api/pins/INOS20000/icon')[2] == (tile/'icon0.png').read_bytes()
    assert get('/app/INOS20000')[2] == get('/')[2] and get('/app/INOS2000x')[0] == 404
    code, answer = post('installs/demo/pins', kate, b'')
    assert code == 409 and 'already pinned' in answer['error']
    tomb = dict(kind='steam', app='750920', name='Tomb', on_quit='stay')
    assert post('installs/other/pins', tomb, b'')[1] == {'title_id': 'INOS20001'}
    assert (root/'app/INOS20001/sce_sys/icon0.png').read_bytes() == b'picture of debian' and get('/api/pins/INOS20001/icon')[0] == 404
    assert post('installs/demo/pins', tomb, b'')[1] == {'title_id': 'INOS20002'}
    assert post('pins/INOS20002/edit', dict(name='Raider', on_quit='stay'), rgb)[0] == 204
    assert json.loads((root/'app/INOS20002/sce_sys/param.json').read_text())['localizedParameters']['en-US']['titleName'] == 'Raider'
    assert pixels((root/'app/INOS20002/sce_sys/icon0.png').read_bytes()) == rgb and pins()[1]['name'] == 'Raider' and pins()[1]['app'] == '750920'
    assert post('pins/INOS20002/edit', dict(name='', on_quit='stay'), b'')[0] == 409 and pins()[1]['name'] == 'Raider'
    # Other changes to the installation keep its pins; its own tile has its own numbers.
    assert post('installs/demo/edit', dict(name='Demo Linux', extra_cmdline=''))[0] == 204 and len(pins()) == 2
    assert post('installs/demo/dashboard')[0] == 204
    assert json.loads((root/'app/INOS10000/sce_sys/param.json').read_text())['deeplinkUri'].endswith('/run/demo')

    # ---- pressed while it's stopped: the app waits for a login as long as it takes
    assert post('pins/INOS20009/start')[0] == 404
    assert post('pins/INOS20002/start', dict(dashboard=True))[0] == 202
    until('Linux is up', lambda: status()['phase'] == 'ready')
    time.sleep(1.5)
    assert status()['pin']['state'] == 'waiting' and 'log in' in status()['pin']['message'] and not started()
    # Another installation's tile, and changes to the tiles, have to wait.
    code, answer = post('pins/INOS20001/start', dict(dashboard=True))
    assert code == 409 and 'Demo Linux is running' in answer['error'] and status()['pin']['title_id'] == 'INOS20002', answer
    assert post('pins/INOS20002/delete')[0] == 409 and post('pins/INOS20002/edit', dict(name='x', on_quit='stay'), b'')[0] == 409
    assert get('/api/installs/demo/apps')[0] == 200
    (root/'run/desktop').touch()
    until('the app starts', lambda: status()['pin']['state'] == 'running')
    assert started() == [['steam', '750920', 'Raider']] and not shell()

    # ---- the frontend's Ctrl+Alt+Backspace menu opens the manager's page, and Linux goes on
    assert post('open') == (202, {}) and shell() == ['manager']
    assert request(LOCAL, port, '/api/open', 'POST')[0] == 403 and shell() == ['manager']
    assert status()['busy'] and status()['phase'] == 'ready'
    (root/'run/shell').unlink()

    # ---- pressed while it runs: Linux comes to the front, and the app that quits leads back to the dashboard
    (root/'run/quit').touch()
    time.sleep(.5)
    assert not shell()                                                  # "stay" isn't followed
    (root/'run/quit').unlink()
    assert post('pins/INOS20000/start', dict(dashboard=True))[0] == 202
    until('the second app starts', lambda: status()['pin']['state'] == 'running')
    assert started()[1:] == [['desktop', 'org.kde.kate.desktop', 'Kate “2”']] and shell() == ['linux']
    time.sleep(.5)
    assert shell() == ['linux'] and status()['busy']
    (root/'run/quit').touch()
    until('the app has quit', lambda: status()['pin']['state'] == 'quit')
    until('the dashboard is there', lambda: shell() == ['linux', 'dashboard'])
    assert status()['busy'] and status()['active'] == 'demo'            # Linux goes on

    # ---- the last one pressed counts
    (root/'run/desktop').unlink()
    for title in ('INOS20000', 'INOS20002'): assert post(f'pins/{title}/start')[0] == 202
    time.sleep(.3)
    (root/'run/desktop').touch()
    until('the last one starts', lambda: status()['pin']['state'] == 'running')
    time.sleep(1)
    assert [row[2] for row in started()[2:]] == ['Raider']
    (root/'run/start-code').write_text('3')
    assert post('pins/INOS20000/start')[0] == 202
    until('it is gone', lambda: status()['pin']['state'] == 'failed')
    assert 'not installed' in status()['pin']['message']

    # ---- Steam is still starting, or updating itself: the game's start is tried again until Steam can take it, and it is started once the game runs
    count = len(started())
    (root/'run/start-code').write_text('10'); (root/'run/steam-waits').touch()
    assert post('pins/INOS20002/start')[0] == 202
    until('it is tried again', lambda: len(started()) > count+2)
    assert started()[count] == ['steam', '750920', 'Raider'] and started()[count+1] == ['steam', '750920', 'Raider', '1']
    assert status()['pin']['state'] == 'starting' and 'as soon as Steam is ready' in status()['pin']['message']
    (root/'run/start-code').write_text('6')
    until('Steam has it', lambda: 'Steam has been asked' in status()['pin']['message'])
    time.sleep(.5)
    assert status()['pin']['state'] == 'starting'
    (root/'run/steam-waits').unlink()
    until('the game runs', lambda: status()['pin']['state'] == 'running')

    # ---- a shutdown ends the waiting: the next session doesn't start an app nobody asked it for
    (root/'run/desktop').unlink(); (root/'run/start-code').unlink()
    count = len(started())
    assert post('pins/INOS20000/start')[0] == 202 and post('shutdown')[0] == 202
    until('it is stopped', lambda: not status()['busy'])
    (root/'run/desktop').touch()
    assert post('run/demo')[0] == 202
    until('Linux is up again', lambda: status()['phase'] == 'ready')
    time.sleep(1.2)
    assert len(started()) == count and status()['pin']['state'] == 'failed'
    assert post('shutdown')[0] == 202
    until('it is stopped again', lambda: not status()['busy'])

    # ---- away with them
    assert post('pins/INOS20000/delete')[0] == 204 and not (root/'app/INOS20000').exists() and not (root/'tiles/INOS20000.png').exists()
    assert [pin['title_id'] for pin in pins()] == ['INOS20002']
    assert post('installs/demo/delete')[0] == 204
    assert sorted(p.name for p in (root/'app').iterdir()) == ['INOS20001'] and not list((root/'tiles').iterdir())
    assert post('pins/INOS20001/delete')[0] == 204 and pins('other') is None


if __name__ == '__main__':
    main(sys.argv[1])
