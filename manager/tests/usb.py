# SPDX-License-Identifier: GPL-3.0-or-later
# USB devices: API, rules, settings and the supervision of usbipd.
#   usb.py <manager built with the test timings> [<host usbipd with the fake backend>]
import http.client
import json
import os
from pathlib import Path
import random
import signal
import socket
import subprocess
import sys
import tempfile
import threading
import time
from server import config, request, wait_port
from sessions import COMPOSITOR, HEAD, LOADER, LOCAL, install_fixture, script

CONTROL_PORT = 19663     # -DIO_USB_CONTROL_PORT of the test build

# A usbipd that speaks only the control protocol and records what it is asked.
HELPER = '''import json, os, socket, time
from pathlib import Path
root = Path(__file__).parent.parent
cfg = json.loads((root/'run/usbipd.json').read_text())
assert cfg['schema'] == 1
server = socket.socket()
server.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
server.bind(('127.0.0.1', cfg['control_port'])); server.listen(1)
server.settimeout(10)
log = (root/'usbipd.log').open('a')
def record(**entry):
    log.write(json.dumps(dict(entry, pid=os.getpid())) + '\\n'); log.flush()
record(op='start', config=cfg)
conn, _ = server.accept()
server.close()
conn.settimeout(None)
session, rules = False, []

def matches(rule, d):
    m = rule['match']
    if 'slot' in m: return m['slot'] == d['slot']
    return (m['vid'], m['pid']) == (d['vid'], d['pid']) and m.get('serial', d.get('serial')) == d.get('serial')

def device(slot, vid, pid, product, serial=None, excluded=None, blocked=None, driver=''):
    d = dict(key=f'{slot}/{vid}:{pid}', bus=int(slot.split('-')[0]), slot=slot, vid=vid, pid=pid, vendor='Fake',
             product=product, speed='high', interfaces=[dict(n=0, **{'class': 3}, driver=driver)],
             excluded=excluded, blocked=blocked, matched_rules=[],
             offer=dict(model=dict(vid=vid, pid=pid), exact=dict(vid=vid, pid=pid, serial=serial) if serial else None,
                        slot=dict(slot=slot)))
    d['class'] = 0
    if serial: d['serial'] = serial
    d['matched_rules'] = [i for i, r in enumerate(rules) if matches(r, d)]
    enabled = [rules[i] for i in d['matched_rules'] if rules[i]['enabled']]
    if blocked and any(r.get('allow_mounted') for r in enabled): d['blocked'] = None
    d['state'] = 'excluded' if excluded else 'blocked' if d['blocked'] else \\
        'attached' if session and enabled else 'visible'
    return d

def status():
    return dict(mode='serve' if session else 'list', slots=dict(used=0, total=8),
        exclusions=[dict(id='sony-hid', reason='Sony controller')],
        devices=[device('1-1', '046d', 'c31c', 'Keyboard', driver='usb_hid0'),
                 device('1-2', '054c', '0ce6', 'DualSense', excluded=dict(id='sony-hid', reason='Sony controller')),
                 device('1-3.2', '0781', '5581', 'Stick', serial='AB12',
                        blocked=dict(id='storage-mounted', reason='Mounted by the PS5'))])

for line in conn.makefile('rb'):
    req = json.loads(line)
    record(**req)
    if (root/'hang').exists():
        time.sleep(60)
    if (root/'slow').exists():
        (root/'slow').unlink()
        time.sleep(2)   # past USB_REPLY_MS, well inside USB_HUNG_MS
    reply = dict(id=req['id'], ok=True)
    if req['op'] == 'hello': reply.update(proto=1, version='test')
    elif req['op'] == 'rules': session, rules = req['session_active'], req['rules']
    elif req['op'] == 'status': reply.update(status())
    conn.sendall(json.dumps(reply).encode() + b'\\n')
    if req['op'] == 'quit': break
record(op='exit')
'''


def rule(name, enabled=True, **match):
    return dict(name=name, enabled=enabled, match=match)


class Manager:
    def __init__(self, exe, root, env=None):
        self.exe, self.root = exe, root
        self.env = dict(os.environ, **(env or {}))
        with socket.socket() as s:
            s.bind((LOCAL, 0)); self.port = s.getsockname()[1]
        (root/'manager.yaml').write_text(json.dumps(config(root, self.port)))
        self.proc = None
        self.start()

    def start(self):
        self.proc = subprocess.Popen([self.exe, '--root', str(self.root)], stderr=subprocess.PIPE, env=self.env)
        wait_port(self.port, self.proc)

    def stop(self):
        if self.proc.poll() is None:
            assert self.post('upgrade')[0] == 202
            assert self.proc.wait(timeout=3) == 0

    def call(self, path, method='GET', body=None, headers=None):
        code, _, data = request(LOCAL, self.port, '/api/' + path, method, body, **(headers or {}))
        return code, json.loads(data) if data else None

    def get(self, path):
        code, reply = self.call(path)
        assert code == 200, (path, code, reply)
        return reply

    # No body unless given: the manager resets a connection whose body it never read.
    def post(self, path, body=None, headers=HEAD):
        return self.call(path, 'POST', body, headers)

    def settings(self, usb):
        return self.post('settings', dict(bind='0.0.0.0', wait_for_pc_collector=False, usb=usb))

    def rules(self, ident, rules):
        return self.post(f'installs/{ident}/usb', dict(rules=rules))


def until(check, seconds=4, what=None):
    stop = time.monotonic() + seconds
    while True:
        value = check()
        if value:
            return value
        assert time.monotonic() < stop, what() if what else check
        time.sleep(.03)


def helper_log(root):
    path = root/'usbipd.log'
    if not path.exists():
        return []
    return [json.loads(line) for line in path.read_text().splitlines(keepends=True) if line.endswith('\n')]


def requests_of(root, op):
    return [entry for entry in helper_log(root) if entry['op'] == op]


def alive(pid):
    try:
        os.kill(pid, 0)
    except ProcessLookupError:
        return False
    return True


def kill_leftovers(root):
    """Fake helpers, loader and compositor still running from this root."""
    for proc in Path('/proc').glob('[0-9]*'):
        try:
            if str(root).encode() in (proc/'cmdline').read_bytes():
                os.kill(int(proc.name), signal.SIGKILL)
        except OSError:
            pass


def yaml_of(root, ident):
    return root/f'configs/{ident}.yaml'


def bundle(root, *paths):
    """The manifest the launcher bundle installs with the files it lists."""
    resources = [dict(name=Path(path).name, path=path) for path in ('bin/inneros-manager.elf', *paths)]
    (root/'bundle-contents.json').write_text(json.dumps(dict(resources=resources), indent=2) + '\n')


def installation(root, ident):
    install_fixture(root, ident)
    cfg = json.loads(yaml_of(root, ident).read_text())
    cfg['storage']['disk_gib'] = 1
    cfg['dashboard']['title_id'] = None  # the host cannot unregister a tile on delete
    yaml_of(root, ident).write_text(json.dumps(cfg))
    with (root/'disks'/ident/'root.img').open('r+b') as f:
        f.truncate(1 << 30)


def check_rules(m):
    root = m.root
    # Installations and settings written before USB support load unchanged.
    assert m.get('settings')['usb'] == dict(enabled=False)
    assert m.get('installs/demo/usb') == dict(rules=[])
    assert all('usb' not in item and 'error' not in item for item in m.get('installs'))
    state = m.get('usb')
    assert (state['enabled'], state['included'], state['mode'], state['session_active'], state['devices']) == \
        (False, False, 'off', False, []), state
    assert m.post('usb/rescan')[0] == 503

    for path, body in [('installs/demo/usb', dict(rules=[])), ('usb/rescan', {}),
                       ('settings', dict(bind='0.0.0.0', wait_for_pc_collector=False, usb=dict(enabled=True)))]:
        assert m.post(path, body, headers={})[0] == 403, path
        assert m.post(path, body, headers={'X-InnerOS': '2'})[0] == 403, path
    assert m.get('settings')['usb']['enabled'] is False

    assert m.call('installs/nothing/usb')[0] == 404
    assert m.rules('nothing', [])[0] == 404
    assert m.call('installs/Bad/usb')[0] == 400
    assert m.call('installs/demo/usb/x')[0] == 404

    good = rule('pad', vid='046d', pid='c31c')
    before = yaml_of(root, 'demo').read_bytes()
    bad_rules = [
        rule('', vid='046d', pid='c31c'), rule('x' * 64, vid='046d', pid='c31c'), rule('a\nb', vid='046d', pid='c31c'),
        rule('é' * 32, vid='046d', pid='c31c'),
        rule(7, vid='046d', pid='c31c'), rule('a', enabled=1, vid='046d', pid='c31c'),
        {'name': 'a', 'match': {'slot': '1-1'}}, {'name': 'a', 'enabled': True},
        dict(good, extra=1), dict(good, allow_mounted=1),
        rule('a'), rule('a', vid='046d'), rule('a', pid='c31c'), rule('a', serial='1'),
        rule('a', vid='046d', pid='c31c', slot='1-1'), rule('a', slot='1-1', serial='1'), rule('a', port='1'),
        rule('a', vid='46d', pid='c31c'), rule('a', vid='046d', pid='c31cc'), rule('a', vid='zzzz', pid='c31c'),
        rule('a', vid=1133, pid='c31c'), rule('a', vid='046d', pid='c31c', serial=''),
        rule('a', vid='046d', pid='c31c', serial='s' * 64), rule('a', vid='046d', pid='c31c', serial='é'),
        rule('a', vid='046d', pid='c31c', serial=None), rule('a', vid='046d', pid='c31c', serial='a\x00b'),
        *(rule('a', slot=slot) for slot in ('', '1', '1-', '-1', '1-3.', '1-.3', '1-3..2', 'a-1', '1-3 ', '1-' + '1' * 30)),
        'pad', None,
    ]
    bodies = [dict(rules=[bad]) for bad in bad_rules] + [dict(rules=[good] * 33), dict(rules={}), dict(rules=None),
                                                         dict(rules=[good], extra=1), {}, []]
    for body in bodies:
        code, reply = m.post('installs/demo/usb', body)
        assert code == 400 and reply['error'], (body, code, reply)
    assert yaml_of(root, 'demo').read_bytes() == before

    other = yaml_of(root, 'other').read_bytes()
    rules = [rule('é' * 31 + 'x', vid='046D', pid='C31C'),
             dict(rule('my stick', vid='0781', pid='5581', serial='AB12'), allow_mounted=True),
             rule('front', enabled=False, slot='1-3.2')]
    stored = json.loads(json.dumps(rules))
    stored[0]['match'] = dict(vid='046d', pid='c31c')
    assert m.rules('demo', rules)[0] == 204
    assert m.get('installs/demo/usb') == dict(rules=stored)
    assert json.loads(yaml_of(root, 'demo').read_text())['usb'] == dict(rules=stored)
    assert yaml_of(root, 'other').read_bytes() == other and m.get('installs/other/usb') == dict(rules=[])
    assert m.rules('other', [rule('spaced', vid='0781', pid='5581', serial='AB 12')])[0] == 204
    assert m.rules('other', [good] * 32)[0] == 204 and len(m.get('installs/other/usb')['rules']) == 32
    assert m.rules('other', [])[0] == 204
    assert 'usb' not in json.loads(yaml_of(root, 'other').read_text())

    # Other edits keep the rules; a restart reads them back.
    edit = dict(name='renamed', extra_cmdline='')
    assert m.post('installs/demo/edit', edit)[0] == 204
    m.stop(); m.start()
    assert m.get('installs/demo/usb') == dict(rules=stored)
    assert next(item for item in m.get('installs') if item['id'] == 'demo')['usb'] == dict(rules=stored)

    # Export and import carry them.
    code, _, archive = request(LOCAL, m.port, '/api/installs/demo/export')
    assert code == 200, code
    client = http.client.HTTPConnection(LOCAL, m.port, timeout=5)
    client.request('POST', '/api/import', archive, {'Content-Type': 'application/gzip', **HEAD})
    reply = client.getresponse()
    body = json.loads(reply.read())
    client.close()
    assert reply.status == 201 and body['id'] != 'demo', (reply.status, body)
    assert m.get(f"installs/{body['id']}/usb") == dict(rules=stored)
    assert m.post(f"installs/{body['id']}/delete")[0] == 204


def check_busy(m):
    """Rules save during any operation, and neither write loses the other."""
    image = m.root/'disks/demo/root.img'
    with image.open('r+b') as f:
        f.write(random.Random(1).randbytes(48 << 20))
    with socket.socket() as s:
        s.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4096)
        s.connect((LOCAL, m.port))
        s.sendall(f'GET /api/installs/demo/export HTTP/1.1\r\nHost: {LOCAL}:{m.port}\r\n\r\n'.encode())
        assert s.recv(16).startswith(b'HTTP/1.1 200')
        stored = m.get('installs/demo/usb')['rules']
        assert m.rules('demo', stored[:2])[0] == 204 and m.get('status')['busy']
        assert m.rules('demo', stored)[0] == 204
    until(lambda: not m.get('status')['busy'], 12)
    assert m.get('installs/demo/usb')['rules'] == stored

    # A conversion rewrites the configuration from the copy it read at its start.
    features = dict(core=['disk_stripe_v1'], frontend=['disk_stripe_v1'])
    (m.root/'component-features.json').write_text(json.dumps(features))
    installation(m.root, 'conv')
    with (m.root/'disks/conv/root.img').open('r+b') as f:
        f.write(random.Random(2).randbytes(96 << 20))
    m.stop(); m.start()
    assert m.rules('conv', stored)[0] == 204
    result = []
    worker = threading.Thread(target=lambda: result.append(slow_post(m, 'installs/conv/convert')))
    worker.start()
    during = 0
    last = stored
    while worker.is_alive():
        if m.get('status')['busy']:
            last = [rule(f'during {during}', slot='1-1')]
            assert m.rules('conv', last)[0] == 204
            during += m.get('status')['busy']
        time.sleep(.01)
    worker.join()
    assert result == [204] and during, (result, during)
    cfg = json.loads(yaml_of(m.root, 'conv').read_text())
    assert cfg['storage']['root_sets'] and cfg['usb'] == dict(rules=last), cfg
    until(lambda: not m.get('status')['busy'])  # released after the reply
    assert m.post('installs/conv/delete')[0] == 204 and m.rules('conv', last)[0] == 404
    assert not yaml_of(m.root, 'conv').exists()
    (m.root/'component-features.json').unlink()
    m.stop(); m.start()


def slow_post(m, path):
    client = http.client.HTTPConnection(LOCAL, m.port, timeout=30)
    client.request('POST', '/api/' + path, '{}', HEAD)
    code = client.getresponse().status
    client.close()
    return code


def check_settings(m):
    for usb in (True, {}, dict(enabled=1), dict(enabled=True, port=1), []):
        assert m.settings(usb)[0] == 400, usb
    assert m.get('settings')['usb']['enabled'] is False
    assert m.settings(dict(enabled=True))[0] == 204
    assert m.get('settings')['usb'] == dict(enabled=True)
    assert json.loads((m.root/'manager.yaml').read_text())['usb'] == dict(enabled=True)
    # A save that does not mention usb keeps it.
    assert m.post('settings', dict(bind='0.0.0.0', wait_for_pc_collector=False))[0] == 204
    assert m.get('settings')['usb']['enabled'] is True
    # A file with the removed usb.port loads and is rewritten without it.
    m.stop()
    settings = json.loads((m.root/'manager.yaml').read_text())
    settings['usb']['port'] = 4000
    (m.root/'manager.yaml').write_text(json.dumps(settings))
    m.start()
    assert m.get('settings')['usb'] == dict(enabled=True)
    assert json.loads((m.root/'manager.yaml').read_text())['usb'] == dict(enabled=True)


def check_leftover(m):
    """A usbipd.elf the running bundle does not list is neither reported nor started."""
    root = m.root
    script(root/'bin/usbipd.elf', HELPER)
    for listed in (False, True):  # no manifest, then one without the helper
        if listed:
            bundle(root)
        m.stop(); m.start()
        state = m.get('usb')
        assert state['enabled'] and not state['included'] and state['mode'] == 'off' and state['error'] is None, state
        assert m.post('usb/rescan')[0] == 503
        run_session(m)  # with rules, which would otherwise start it
        time.sleep(.5)
        assert not m.get('usb')['included'] and not helper_log(root)
        end_session(m)


def check_list(m):
    root = m.root
    bundle(root, 'bin/usbipd.elf')
    m.stop(); m.start()
    state = until(lambda: (s := m.get('usb'))['devices'] and s, what=lambda: (m.get('usb'), helper_log(root)))
    assert state['included'] and state['mode'] == 'list' and state['error'] is None and state['install'] == ''
    assert state['slots'] == dict(used=0, total=8) and state['exclusions'] == [dict(id='sony-hid', reason='Sony controller')]
    keyboard, pad, stick = state['devices']
    assert keyboard['state'] == 'visible' and keyboard['offer'] == \
        dict(model=dict(vid='046d', pid='c31c'), exact=None, slot=dict(slot='1-1'))
    assert pad['state'] == 'excluded' and pad['excluded'] == dict(id='sony-hid', reason='Sony controller')
    assert stick['state'] == 'blocked' and stick['blocked']['id'] == 'storage-mounted'
    assert stick['offer'] == dict(model=dict(vid='0781', pid='5581'), exact=dict(vid='0781', pid='5581', serial='AB12'),
                                  slot=dict(slot='1-3.2'))
    started = requests_of(root, 'start')[0]['config']
    assert started == dict(schema=1, control_port=CONTROL_PORT, usbip_port=3240), started
    hello = requests_of(root, 'hello')[0]
    assert hello['proto'] == 1
    pushed = requests_of(root, 'rules')[-1]
    assert pushed['session_active'] is False and pushed['rules'] == []
    ids = [entry['id'] for entry in helper_log(root) if 'id' in entry]
    assert len(set(ids)) == len(ids)
    assert m.post('usb/rescan')[0] == 204
    until(lambda: requests_of(root, 'rescan'))
    # With the page closed and no session the helper is told to quit.
    pid = hello['pid']
    until(lambda: requests_of(root, 'quit') and not alive(pid), 5)
    assert m.post('usb/rescan')[0] == 503


def run_session(m, ident='demo'):
    for name in ('ready', 'frontend-loading'):
        (m.root/'run'/name).unlink(missing_ok=True)
    assert m.post('run/' + ident, {'dashboard': False})[0] == 202
    until(lambda: (m.root/'run/frontend-loading').exists(), what=lambda: m.get('status'))
    (m.root/'run/ready').touch()
    until(lambda: m.get('status')['phase'] == 'ready', what=lambda: m.get('status'))


def end_session(m):
    assert m.post('shutdown')[0] == 202
    until(lambda: not m.get('status')['busy'])
    assert m.get('status')['message'] == 'Last session shut down'


def serving(root, pid=None):
    """The last rules a helper (other than pid) was given for a session."""
    pushed = [entry for entry in requests_of(root, 'rules') if entry['session_active'] and entry['pid'] != pid]
    return pushed[-1] if pushed else None


def check_session(m):
    root = m.root
    stored = m.get('installs/demo/usb')['rules']
    (root/'usbipd.log').unlink()
    run_session(m)
    # No page: the session's rules alone start the helper.
    pushed = until(lambda: serving(root))
    assert pushed['rules'] == stored
    state = until(lambda: (s := m.get('usb'))['mode'] == 'serve' and s['devices'] and s)
    assert state['session_active'] and state['install'] == 'demo'
    assert [d['state'] for d in state['devices']] == ['attached', 'excluded', 'attached'], state['devices']

    # An edit reaches the helper at once; another installation's does not.
    assert m.rules('demo', stored[:1])[0] == 204
    until(lambda: serving(root)['rules'] == stored[:1])
    count = len(requests_of(root, 'rules'))
    assert m.rules('other', [rule('pad', slot='9-9')])[0] == 204
    time.sleep(.3)
    assert len(requests_of(root, 'rules')) == count

    # The helper dies mid-session: it is restarted with the same rules.
    first = pushed['pid']
    os.kill(first, signal.SIGKILL)
    state = until(lambda: (s := m.get('usb'))['error'] and s)
    assert state['mode'] == 'off' and state['devices'] == [] and state['session_active']
    again = until(lambda: serving(root, first), 5)
    assert again['rules'] == stored[:1]
    until(lambda: (s := m.get('usb'))['mode'] == 'serve' and s['error'] is None)
    assert m.get('status')['phase'] == 'ready'

    # A helper that is late, as with a device that does not answer, is shown busy and keeps its devices.
    slow = again['pid']
    (root/'slow').touch()
    state = until(lambda: (s := m.get('usb'))['error'] and s, 8)
    assert 'busy' in state['error'] and state['session_active'], state
    until(lambda: (s := m.get('usb'))['error'] is None and s['mode'] == 'serve', 8)
    assert alive(slow) and serving(root)['pid'] == slow

    # A hung helper delays nothing; it is dropped and replaced.
    hung = again['pid']
    (root/'hang').touch()
    start = time.monotonic()
    while time.monotonic() - start < .8:
        before = time.monotonic()
        m.get('usb'); m.get('status')
        assert m.rules('demo', stored)[0] == 204
        assert time.monotonic() - before < .4
        time.sleep(.05)
    until(lambda: (m.get('usb')['error'] or '').startswith('The USB helper stopped'), 8)
    # A hung helper would keep its claims, so its process is ended.
    until(lambda: not alive(hung))
    (root/'hang').unlink()
    state = until(lambda: (s := m.get('usb'))['mode'] == 'serve' and s['error'] is None and s, 8)
    assert serving(root, first)['pid'] != again['pid'] and serving(root)['rules'] == stored

    time.sleep(2)   # past the page's hold: the session alone keeps the helper
    last = serving(root)['pid']
    assert alive(last) and not [e for e in requests_of(root, 'quit') if e['pid'] == last]
    end_session(m)
    until(lambda: not alive(last), 4)
    ops = [e for e in helper_log(root) if e['pid'] == last]
    ended = next(i for i, e in enumerate(ops) if e['op'] == 'rules' and not e['session_active'])
    assert ops[ended]['rules'] == [] and ended < next(i for i, e in enumerate(ops) if e['op'] == 'quit')

    # A session with no enabled rule does not start the helper.
    assert m.rules('demo', [rule('off', enabled=False, slot='1-1')])[0] == 204
    (root/'usbipd.log').unlink()
    run_session(m)
    time.sleep(.5)
    assert not helper_log(root)
    assert m.rules('demo', stored)[0] == 204
    until(lambda: serving(root))
    # Turning USB off releases everything, session or not.
    pid = serving(root)['pid']
    assert m.settings(dict(enabled=False))[0] == 204
    until(lambda: not alive(pid))
    assert m.get('usb')['mode'] == 'off'
    assert m.settings(dict(enabled=True))[0] == 204
    until(lambda: serving(root, pid))
    end_session(m)

    # A second installation has its own rules: saved while stopped, used when it starts.
    # A save before its frontend is ready reaches the helper too.
    theirs = [rule('theirs', slot='9-9')]
    assert m.rules('other', theirs)[0] == 204
    for name in ('ready', 'frontend-loading'):
        (root/'run'/name).unlink(missing_ok=True)
    assert m.post('run/other', {'dashboard': False})[0] == 202
    until(lambda: serving(root) and serving(root)['rules'] == theirs, what=lambda: helper_log(root))
    until(lambda: (root/'run/frontend-loading').exists())
    assert m.get('status')['phase'] != 'ready'
    early = theirs + [rule('early', slot='9-8')]
    assert m.rules('other', early)[0] == 204
    until(lambda: serving(root)['rules'] == early)
    (root/'run/ready').touch()
    until(lambda: m.get('status')['phase'] == 'ready')
    assert m.get('usb')['install'] == 'other' and m.get('installs/demo/usb')['rules'] == stored
    end_session(m)


def check_broken(m):
    """A helper that exits at once, or is missing, never holds up a session."""
    root = m.root
    for body in ('raise SystemExit(1)\n', None):
        # Past the page's hold, with no session, the helper is stopped and its last error forgotten.
        time.sleep(2.5)
        until(lambda: not any(alive(entry['pid']) for entry in helper_log(root)), 6)
        path = root/'bin/usbipd.elf'
        path.unlink()
        if body:
            script(path, body)
        before = time.monotonic()
        run_session(m)
        assert time.monotonic() - before < 3
        state = until(lambda: (s := m.get('usb'))['error'] and s, 5)
        assert state['included'] and state['mode'] == 'off'
        assert ('did not start listening' if body else 'Could not start') in state['error'], state
        before = time.monotonic()
        end_session(m)
        assert time.monotonic() - before < 2
        if body:
            script(path, HELPER)


def check_real(m, usbipd):
    """The same control protocol against usbipd's own fake backend."""
    root = m.root
    devices = root/'devices.json'
    keyboard = dict(slot='1-1', vid='046d', pid='c31c', vendor='Logi', product='Keyboard', speed='low',
                    interfaces=[{'class': 3, 'subclass': 1, 'protocol': 1, 'driver': 'usb_hid0'}])
    pad = dict(slot='1-2', vid='054c', pid='0ce6', product='DualSense',
               interfaces=[{'class': 3, 'subclass': 0, 'protocol': 0, 'driver': 'usb_hid1'}])
    # The PS5's Bluetooth radio: nothing is offered unless the helper finds it where it belongs.
    radio = dict(slot='0-1', vid='0e8d', pid='3603', product='WirelessDevice',
                 interfaces=[{'class': 0xe0, 'subclass': 1, 'protocol': 1, 'driver': ''}])
    devices.write_text(json.dumps(dict(devices=[keyboard, pad])))
    assert m.settings(dict(enabled=True))[0] == 204
    (root/'bin').mkdir(exist_ok=True)
    (root/'bin/usbipd.elf').symlink_to(usbipd)
    bundle(root, 'bin/usbipd.elf')
    m.stop(); m.start()
    state = until(lambda: (s := m.get('usb'))['devices'] and s)
    assert state['mode'] == 'list' and state['error'] is None, state
    assert [d['excluded']['id'] for d in state['devices'] if d['slot'] == '1-1'] == ['radio-not-identified'], state
    devices.write_text(json.dumps(dict(devices=[radio, keyboard, pad])))
    assert m.post('usb/rescan')[0] == 204
    state = until(lambda: len((s := m.get('usb'))['devices']) == 3 and
                  all(d['excluded'] is None for d in s['devices'] if d['slot'] == '1-1') and s)
    by_slot = {d['slot']: d for d in state['devices']}
    assert by_slot['0-1']['excluded']['id'] == 'internal-radio', by_slot
    assert by_slot['1-1']['state'] == 'visible' and by_slot['1-1']['excluded'] is None, by_slot
    assert by_slot['1-1']['offer']['model'] == dict(vid='046d', pid='c31c')
    assert by_slot['1-1']['offer']['slot'] == dict(slot='1-1') and by_slot['1-1']['offer']['exact'] is None
    assert by_slot['1-2']['state'] == 'excluded' and by_slot['1-2']['excluded']['reason'], by_slot
    assert state['slots']['total'] == 8 and state['exclusions']

    # The longest name the manager stores; usbipd refuses the whole set for one it will not take.
    assert m.rules('demo', [rule('é' * 31 + 'x', **by_slot['1-1']['offer']['model'])])[0] == 204
    run_session(m)
    attached = lambda: (s := m.get('usb'))['mode'] == 'serve' and \
        any(d['slot'] == '1-1' and d['state'] == 'attached' for d in s['devices']) and s
    state = until(attached, what=lambda: m.get('usb'))
    assert next(d for d in state['devices'] if d['slot'] == '1-1')['matched_rules'] == [0]
    # The exported list is what USB/IP DEVLIST shows.
    with socket.create_connection((LOCAL, 3240), timeout=2) as s:
        s.sendall(bytes.fromhex('0111800500000000'))
        head = s.makefile('rb').read(12 + 312)
    assert head[:12] == bytes.fromhex('011100050000000000000001') and head[12+256:12+288].rstrip(b'\0') == b'1-1', head
    # Unplug, then plug in again: a rescan picks each up.
    (root/'devices.new').write_text(json.dumps(dict(devices=[radio, pad])))
    (root/'devices.new').replace(devices)
    assert m.post('usb/rescan')[0] == 204
    until(lambda: sorted(d['slot'] for d in m.get('usb')['devices']) == ['0-1', '1-2'],
          what=lambda: m.get('usb')['devices'])
    (root/'devices.new').write_text(json.dumps(dict(devices=[radio, keyboard, pad])))
    (root/'devices.new').replace(devices)
    assert m.post('usb/rescan')[0] == 204
    until(attached)
    # Two installations: the stopped one's rules wait, an edit of the running one acts at once.
    mouse = dict(slot='1-3', vid='046d', pid='c077', product='Mouse', speed='low',
                 interfaces=[{'class': 3, 'subclass': 1, 'protocol': 2, 'driver': 'usb_hid2'}])
    (root/'devices.new').write_text(json.dumps(dict(devices=[radio, keyboard, pad, mouse])))
    (root/'devices.new').replace(devices)
    assert m.post('usb/rescan')[0] == 204
    states = lambda: {d['slot']: d['state'] for d in m.get('usb')['devices']}
    expect = lambda kb, ms: until(lambda: (s := states()).get('1-1') == kb and s.get('1-3') == ms,
                                  what=lambda: states())
    expect('attached', 'visible')
    assert m.rules('other', [rule('mouse', slot='1-3')])[0] == 204
    time.sleep(.3)
    assert states()['1-3'] == 'visible'
    kb = m.get('installs/demo/usb')['rules']
    assert m.rules('demo', kb + [rule('mouse too', slot='1-3')])[0] == 204
    expect('attached', 'attached')
    assert m.rules('demo', kb + [rule('mouse too', enabled=False, slot='1-3')])[0] == 204
    expect('attached', 'visible')
    assert m.rules('demo', [])[0] == 204
    expect('visible', 'visible')
    assert m.rules('demo', kb)[0] == 204
    expect('attached', 'visible')
    end_session(m)
    until(lambda: (s := m.get('usb'))['mode'] == 'list' and
          all(d['state'] != 'attached' for d in s['devices']), what=lambda: m.get('usb'))
    run_session(m, 'other')
    expect('visible', 'attached')
    assert m.get('usb')['install'] == 'other'
    end_session(m)


def main(exe, usbipd=None):
    with tempfile.TemporaryDirectory(prefix='inos-usb-') as tmp:
        root = Path(tmp)
        env = {}
        if usbipd:
            env = dict(USBIPD_CONFIG=str(root/'run/usbipd.json'), USBIPD_FAKE=str(root/'devices.json'))
        m = Manager(exe, root, env)
        try:
            for ident in ('demo', 'other'):
                installation(root, ident)
            script(root/'bin/loader.elf', LOADER)
            script(root/'native/bin/ps5wl-compositor.elf', COMPOSITOR)
            if usbipd:
                check_real(m, Path(usbipd).resolve())
            else:
                check_rules(m)
                check_busy(m)
                check_settings(m)
                check_leftover(m)
                check_list(m)
                check_session(m)
                check_broken(m)
            m.stop()
        finally:
            kill_leftovers(root)
            m.proc.wait()
    print('USB rules, settings, API and helper supervision passed')


if __name__ == '__main__':
    main(*sys.argv[1:])
