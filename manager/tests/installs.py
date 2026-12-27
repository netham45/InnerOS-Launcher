# SPDX-License-Identifier: GPL-3.0-or-later
import base64
import configparser
from contextlib import contextmanager
import errno
import hashlib
import http.client
import json
import os
from pathlib import Path
import random
import re
import signal
import socket
import struct
import subprocess
import sys
import tempfile
import time
from server import config, request, wait_port
from sessions import LOCAL, HEAD, LOADER, script

GIB = 1 << 30
STRIPE = 65536
MIB = 1 << 20
SWAP_API = '/api/settings/swap'


def reports_allocation(directory):
    """A compressing filesystem (ZFS) accepts posix_fallocate and gives the file no blocks: there st_blocks says nothing about preallocation."""
    with tempfile.NamedTemporaryFile(dir=directory) as probe:
        os.posix_fallocate(probe.fileno(),0,MIB)
        os.fsync(probe.fileno())
        return os.fstat(probe.fileno()).st_blocks*512 >= MIB
INSTALLER = '''import hashlib, json, os
from pathlib import Path
s = dict(line.split('=',1) for line in Path(os.environ['PS5WL_SESSION_CONFIG']).read_text().splitlines())
assert s['root.fstype'] == 'squashfs' and s['disk.0'].endswith('provisioner.squashfs:ro')
assert s['disk.1'].endswith('config.raw:ro') and s['disk.3'].endswith('result.raw')
assert s['disk.2'].endswith(('/root.img', ':stripe1'))
assert s['cmdline.extra']=='inneros.config_raw=/dev/vdb inneros.result_raw=/dev/vdd'
assert os.environ['PS5WL_CPUS'] == 'all'
assert os.environ['PS5WL_MESA_CACHE_NAME'] == 'installer-cold'
header, raw = Path(s['disk.1'][:-3]).read_bytes().split(b'\\n',1)
raw = raw[:int(header.rsplit(b' ',1)[1])]
profile = json.loads(raw)['profile']
result = json.dumps(dict(schema_version=1,state='complete',profile=profile,config_sha256=hashlib.sha256(raw).hexdigest(),
 os_release={'ID':profile},boot=dict(method='direct',root='/',init='/sbin/init'))).encode()
with open(s['disk.3'],'r+b') as f:
    f.write(b'INNEROS-RESULT-RAW 1 %d\\n'%len(result)+result)
Path(s['result.path']).write_text('{"last_session":{"clean":true,"reason":"guest_poweroff","halt_errno":0}}')
'''


def raw_file(path, magic, payload):
    b = json.dumps(payload).encode()
    path.write_bytes(f'{magic} 1 {len(b)}\n'.encode()+b)


def verify_config(path, images):
    h, b = path.read_bytes().split(b'\n',1)
    magic, ver, size = h.split()
    assert magic == b'INNEROS-CONFIG-RAW' and ver == b'1'
    content = b[:int(size)]
    assert len(path.read_bytes()) % 512 == 0 and not any(b[int(size):])
    if (images/'provisioner/runtime/config.py').is_file():
        sys.path.insert(0,str(images/'provisioner/runtime'))
        from config import load_config, config_digest
        c = load_config(content)
        assert hashlib.sha256(content).hexdigest() == config_digest(c)
    else:
        c = json.loads(content)
    assert c['target'] == {'allow_format':True,'device':'/dev/vdc'}
    assert c['user']['password_hash'].startswith('$6$') and 'SecretPassword' not in repr(c)
    assert c['packages'] == ['htop','curl'] and c['on_success'] == 'poweroff'
    salt = c['user']['password_hash'].split('$')[2]
    expected = subprocess.check_output(['openssl','passwd','-6','-salt',salt,'SecretPassword'],text=True).strip()
    assert c['user']['password_hash'] == expected
    return content


def sparse_hash(path):
    """Hash a canonical sparse representation: extent positions and bytes,
    implicit zero ranges, and logical size. No multi-GiB zero reads."""
    h = hashlib.sha256()
    length = path.stat().st_size
    h.update(struct.pack('<Q',length))
    with path.open('rb',buffering=0) as f:
        at = 0
        while at < length:
            try: start = os.lseek(f.fileno(),at,os.SEEK_DATA)
            except OSError as e:
                if e.errno == errno.ENXIO: break
                raise
            end = os.lseek(f.fileno(),start,os.SEEK_HOLE)
            f.seek(start)
            while start < end:
                b = f.read(min(4096,end-start))
                if any(b): h.update(struct.pack('<QI',start,len(b))+b)
                start += len(b)
            at = end
    return h.digest()


def install_config(root, ident, size):
    return dict(schema=1,id=ident,name='Sparse demo',distro=dict(profile='debian',release=None,packages=[]),
                hostname='demo',timezone='Etc/UTC',user=dict(name='inneros',admin=True,ssh_authorized_keys=[]),
                storage=dict(location='internal',dir=str(root/'disks'/ident),disk_gib=size),
                memory=dict(vram_mib=4096),boot=dict(extra_cmdline='',root_part=0,root_opts=''),
                dashboard=dict(title_id=None))


def check_migration(exe):
    with tempfile.TemporaryDirectory(prefix='inos-') as tmp:
        root = Path(tmp)
        with socket.socket() as s: s.bind((LOCAL,0)); port=s.getsockname()[1]
        (root/'manager.yaml').write_text(json.dumps(config(root,port)))
        (root/'configs').mkdir()
        shared = root/'swap.img'
        (root/'unrelated').mkdir()
        unrelated_swap = root/'unrelated/swap.img'
        unrelated_swap.write_bytes(b'outside installation directories')
        originals = {}
        for name, size in [('empty',0),('small',1),('large',2),('alias',3)]:
            disk = root/'disks'/name; disk.mkdir(parents=True)
            image = disk/'root.img'; image.write_bytes(name.encode())
            cfg = install_config(root,name,24)
            if size:
                cfg['storage']['swap_gib'] = size
            (root/'configs'/f'{name}.yaml').write_text(json.dumps(cfg))
            swap = disk/'swap.img'
            if name == 'alias':
                with image.open('r+b') as f: f.truncate(size*GIB)
                swap.hardlink_to(image)
            elif size:
                with swap.open('wb') as f: f.write(name.encode()); f.truncate(size*GIB)
            originals[name] = image.stat()
        largest = (root/'disks/large/swap.img').stat()
        (root/'disks/stray').touch()
        (root/'disks/linked').symlink_to(unrelated_swap.parent, target_is_directory=True)
        for attempt in range(2):
            if attempt:
                with (root/'disks/small/swap.img').open('wb') as f: f.truncate(3*GIB)
            proc = subprocess.Popen([exe,'--root',tmp],stderr=subprocess.PIPE)
            try:
                wait_port(port,proc)
                assert json.loads(request(LOCAL,port,'/api/settings')[2])['swap_gib'] == 2
                assert json.loads((root/'manager.yaml').read_text())['swap_gib'] == 2
                assert (shared.stat().st_ino,shared.stat().st_size) == (largest.st_ino,2*GIB)
                with shared.open('rb') as f: assert f.read(5) == b'large'
                assert unrelated_swap.read_bytes() == b'outside installation directories'
                for name, original in originals.items():
                    disk = root/'disks'/name
                    assert not (disk/'swap.img').exists()
                    assert json.loads((root/'configs'/f'{name}.yaml').read_text()) == install_config(root,name,24)
                    image = disk/'root.img'
                    assert (image.stat().st_ino,image.stat().st_size) == (original.st_ino,original.st_size)
                    with image.open('rb') as f: assert f.read(len(name)) == name.encode()
                assert request(LOCAL,port,'/api/upgrade','POST',{},**HEAD)[0]==202
                assert proc.wait(timeout=2)==0
            finally:
                if proc.poll() is None: proc.kill(); proc.wait()


def enable_swap(root, port):
    swap = root/'swap.img'
    stage = root/'swap.img.new'
    for value in (-1, 1.5, True, 1 << 33):
        assert request(LOCAL,port,SWAP_API,'POST',{'swap_gib':value},**HEAD)[0]==400
    stage.touch()
    code, _, body = request(LOCAL,port,SWAP_API,'POST',{'swap_gib':1},**HEAD)
    assert code == 409 and f'allocate swap image (errno {errno.EEXIST})' in json.loads(body)['error']
    assert not swap.exists() and json.loads(request(LOCAL,port,'/api/settings')[2])['swap_gib'] == 0
    stage.unlink()
    assert request(LOCAL,port,SWAP_API,'POST',{'swap_gib':1},**HEAD)[0]==204
    assert swap.stat().st_size == GIB and (swap.stat().st_blocks * 512 >= GIB or not reports_allocation(root))
    assert json.loads((root/'manager.yaml').read_text())['swap_gib'] == 1
    inode = swap.stat().st_ino
    assert request(LOCAL,port,SWAP_API,'POST',{'swap_gib':1},**HEAD)[0]==204
    assert swap.stat().st_ino == inode


def check_archive(root, port):
    folder = root/'disks/sparse'; folder.mkdir()
    rf = folder/'root.img'; rand = random.Random(5)
    with rf.open('wb') as f:
        f.truncate(8*GIB)
        for off in (0, 2*GIB, 3*GIB, 8*GIB-4096):
            f.seek(off); f.write(rand.randbytes(4096))
    c = install_config(root,'sparse',8)
    c['boot']['share_localhost'] = True
    (root/'configs/sparse.yaml').write_text(json.dumps(c)); (root/'state/sparse.json').write_text('{"state":"complete"}')
    status, h, payload = request(LOCAL,port,'/api/installs/sparse/export')
    # ZFS has data extents of a whole record: the zeros around each 4 KiB are in the archive, compressed
    allocated, spare = (rf.stat().st_blocks*512, 2048) if reports_allocation(root) else (4*4096, 8192)
    assert status==200 and h['Content-Type']=='application/gzip' and abs(len(payload)-allocated)<spare, (status,len(payload))
    # what the page asks before a download, so that a refusal is shown and not saved as the archive
    assert request(LOCAL,port,'/api/installs/sparse/export','POST',{},**HEAD)[0]==204
    rf.rename(folder/'moved')
    code, _, body = request(LOCAL,port,'/api/installs/sparse/export','POST',{},**HEAD)
    assert code==409 and b'Could not read the disk image' in body, (code,body)
    (folder/'moved').rename(rf)
    p = subprocess.run(['tar','-tzf','-'],input=payload,capture_output=True,check=True)
    assert p.stdout.splitlines() == [b'config.yaml',b'state.json',b'root.img']
    def upload(data):
        with_request = http.client.HTTPConnection(LOCAL,port,timeout=3)
        try:
            with_request.request('POST','/api/import',data,{'Content-Type':'application/gzip',**HEAD})
            r=with_request.getresponse(); return r.status,json.loads(r.read())
        finally: with_request.close()
    assert upload(payload[:-2])[0] == 400
    # refused at its first block: the sender of a large body still gets the reason, not a reset
    assert upload(bytes(8<<20))[0] == 400
    assert upload(payload+b'x')[0] == 400
    with tempfile.TemporaryDirectory(dir=root) as tmp:           # an archive without a section every installation has
        (Path(tmp)/'config.yaml').write_text(json.dumps({k:v for k,v in c.items() if k != 'boot'}))
        assert upload(subprocess.check_output(['tar','-czf','-','-C',tmp,'config.yaml']))[0] == 400
    assert not list((root/'disks').glob('.import*'))
    code, o = upload(payload)
    assert code==201 and o['id']!='sparse', (code,o)
    imported=root/'disks'/o['id']/'root.img'
    assert imported.stat().st_size == rf.stat().st_size and sparse_hash(rf)==sparse_hash(imported)
    edit=dict(name='Grown',extra_cmdline='test=1')
    api = '/api/installs/'+o['id']
    yaml = root/'configs'/f"{o['id']}.yaml"
    before = json.loads(yaml.read_text())
    assert 'network' not in before and 'memory' not in before   # the saved config's memory split was dropped when it was loaded for export
    assert 'share_localhost' not in before['boot']              # an archive cannot turn localhost sharing on
    # Installations saved by earlier launchers carry obsolete sections: they still load, and the next save drops them.
    yaml.write_text(json.dumps(dict(before,network=dict(ssh_forward=False),memory=dict(system_ram_gib=5,vram_mib=4611))))
    boot = (root/'run/boot.json').read_bytes()
    assert request(LOCAL,port,'/api/installs')[0] == 200
    assert request(LOCAL,port,api+'/grow')[0] == 200
    status = json.loads(request(LOCAL,port,'/api/status')[2])
    assert not status['busy'] and status['phase'] == 'idle' and 'operation' not in status
    assert (root/'run/boot.json').read_bytes() == boot
    rename = dict(edit,name='Renamed',extra_cmdline='')
    assert request(LOCAL,port,api+'/edit','POST',rename,**HEAD)[0]==204
    assert json.loads(yaml.read_text()) == dict(before,name='Renamed')
    assert request(LOCAL,port,api+'/edit','POST',dict(edit,disk_gib=7),**HEAD)[0]==409
    code, _, body = request(LOCAL,port,api+'/grow')
    capacity = json.loads(body)
    assert code == 200 and capacity['disk_gib'] == 8 and capacity['max_add_gib'] >= 1
    for size in (-1, 0, 1.5, capacity['max_add_gib']+1):
        assert request(LOCAL,port,api+'/grow','POST',{'add_gib':size},**HEAD)[0]==409
        assert imported.stat().st_size == 8*GIB
    assert request(LOCAL,port,api+'/grow','POST',{'add_gib':1},**HEAD)[0]==204
    assert request(LOCAL,port,api+'/edit','POST',edit,**HEAD)[0]==204
    assert imported.stat().st_size==9*GIB
    edited = json.loads(yaml.read_text())
    assert edited['name'] == 'Grown'
    assert edited['storage']['disk_gib'] == 9 and 'memory' not in edited
    assert edited['boot']['extra_cmdline'] == 'test=1' and 'network' not in edited
    assert 'share_localhost' not in edited['boot']
    assert request(LOCAL,port,api+'/edit','POST',dict(edit,share_localhost=1),**HEAD)[0]==409
    for value in (True, False):
        assert request(LOCAL,port,api+'/edit','POST',dict(edit,share_localhost=value),**HEAD)[0]==204
        assert json.loads(yaml.read_text())['boot'].get('share_localhost', False) is value
    assert not (imported.parent/'swap.img').exists()
    shared = root/'swap.img'
    shared_inode = shared.stat().st_ino
    with tempfile.TemporaryDirectory(dir=root) as tmp:
        legacy = Path(tmp)
        c['storage']['swap_gib'] = 2
        c['memory'] = dict(system_ram_gib=5,vram_mib=4608)   # an archive exported by a launcher with the memory split
        (legacy/'config.yaml').write_text(json.dumps(c))
        (legacy/'state.json').write_text('{"state":"complete"}')
        (legacy/'root.img').hardlink_to(rf)
        with (legacy/'swap.img').open('wb') as f: f.write(b'stale swap'); f.truncate(2*GIB)
        old_tar = subprocess.check_output(['tar','--sparse','--format=pax','-czf','-','-C',tmp,
                                           'config.yaml','state.json','root.img','swap.img'])
    code, old = upload(old_tar)
    assert code == 201, old
    old_disk = root/'disks'/old['id']
    old_config = json.loads((root/'configs'/f"{old['id']}.yaml").read_text())
    assert sparse_hash(old_disk/'root.img') == sparse_hash(rf)
    assert not (old_disk/'swap.img').exists() and 'swap_gib' not in old_config['storage'] and 'memory' not in old_config
    assert shared.stat().st_ino == shared_inode and json.loads((root/'manager.yaml').read_text())['swap_gib'] == 1
    assert request(LOCAL,port,api+'/delete','POST',{},**HEAD)[0]==204 and not imported.exists()
    assert shared.stat().st_ino == shared_inode
    assert request(LOCAL,port,SWAP_API,'POST',{'swap_gib':0},**HEAD)[0]==204
    assert not list(root.glob('swap.img*')) and json.loads((root/'manager.yaml').read_text())['swap_gib'] == 0


def check_create(root, port, images, ident, profile, minimum, size=None, part=8, count=None, autologin=None):
    form = dict(id=ident,name='New',hostname=ident,username='inneros',password='SecretPassword',profile=profile,
                location='internal',disk_gib=minimum,packages=['htop','curl'])
    if autologin is not None: form['autologin'] = autologin
    code, _, body = request(LOCAL,port,'/api/installs','POST',dict(form,disk_gib=minimum-1),**HEAD)
    assert code == 409 and f'{profile} requires at least {minimum} GiB' in json.loads(body)['error']
    assert request(LOCAL,port,'/api/installs','POST',dict(form,disk_gib=size or minimum),**HEAD)[0] == 202
    status = lambda: json.loads(request(LOCAL,port,'/api/status')[2])
    stop = time.monotonic()+3
    while status()['busy'] and time.monotonic()<stop: time.sleep(.04)
    assert not status()['busy'], status()
    state = root/f'state/{ident}.json'
    assert json.loads(state.read_text())['state']=='complete', state.read_text()
    disk = root/'disks'/ident
    if size:
        assert not (disk/'root.img').exists()
        parts = check_set(disk/'root/set-0',size,MIB,part=part,count=count)  # new root sets use 1 MiB stripes
        assert all(p.stat().st_blocks <= 1 for p in parts)  # sparse; ZFS counts one block for an empty file
        assert f'disk.2={set_recipe(size,MIB,parts)}:stripe1\n' in (root/'run/session.conf').read_text()
    else:
        assert (disk/'root.img').stat().st_size==minimum*GIB and (disk/'root.img').stat().st_blocks<=1
    assert not (disk/'swap.img').exists()
    data = verify_config(disk/'config.raw',images)
    assert json.loads(data)['profile']==profile and b'SecretPassword' not in (root/f'configs/{ident}.yaml').read_bytes()
    # an installer that knows the option always gets an explicit choice; an older one must not see the field
    supported = 'autologin_config' in json.loads((root/'installer/profiles.json').read_text())['profiles'][profile]
    assert json.loads(data)['user'].get('autologin') is (bool(autologin) if supported else None)
    assert json.loads((root/f'configs/{ident}.yaml').read_text())['user'].get('autologin', False) is bool(autologin)
    assert json.loads(state.read_text())['autologin'] is bool(autologin)
    assert (disk/'result.raw').stat().st_size==1049088
    return data


def autologin_dropin(recipe):
    """The display manager drop-in on the recipe's kernel command line, or None."""
    line = next(l for l in recipe.splitlines() if l.startswith('cmdline.extra='))
    key = 'systemd.set_credential_binary=systemd.unit-dropin.display-manager.service:'
    return base64.b64decode(line.split(key)[1],validate=True).decode() if key in line else None


def apply_dropin(dropin, file, directory):
    """Runs the drop-in's command on a copy of the display manager's file, as systemd would."""
    command, = re.fullmatch(r"\[Service\]\nExecStartPre=-\+sh -c '([^'%\\]*)'\n",dropin).groups()
    local = directory/file.lstrip('/')
    command = command.replace('$$','$').replace(str(Path(file).parent),str(local.parent)).replace('ExecStartPre=','')
    assert str(local) in command
    subprocess.run(['sh','-c',command],check=True)
    return local.read_text()


def check_autologin(root, port, session_helper):
    post = lambda ident, body: request(LOCAL,port,f'/api/installs/{ident}/edit','POST',dict(name='New',extra_cmdline='')|body,**HEAD)
    def recipe(ident, applied):
        return subprocess.check_output([session_helper,'recipe',str(root),str(root/f'configs/{ident}.yaml'),'true','0','run'],
                                       text=True,env={**os.environ,**({'RECIPE_AUTOLOGIN':'1'} if applied else {})})
    form = dict(id='refused',name='New',hostname='refused',username='inneros',password='SecretPassword',profile='arch',
                location='internal',disk_gib=40,packages=[])
    for profile, value in (('arch',True),('debian',1),('debian',None)):
        assert request(LOCAL,port,'/api/installs','POST',dict(form,profile=profile,autologin=value),**HEAD)[0] == 409
        assert not (root/'configs/refused.yaml').exists()
    assert post('new-arch',dict(autologin=True))[0] == 409 and post('new-arch',dict(autologin=False))[0] == 204
    assert post('new',dict(autologin='true'))[0] == 409

    stock = '# GDM configuration storage\n\n[daemon]\n#  AutomaticLoginEnable = true\nWaylandEnable=true\n\n[security]\n'
    with tempfile.TemporaryDirectory(dir=root) as tmp:
        guest = Path(tmp)
        gdm = guest/'etc/gdm3/daemon.conf'; gdm.parent.mkdir(parents=True); gdm.write_text(stock)
        assert autologin_dropin(recipe('new',False)) is None          # nothing changed: nothing is sent
        assert post('new',dict(autologin=True))[0] == 204
        assert post('new',{})[0] == 204                                # omitted: unchanged
        assert autologin_dropin(recipe('new',True)) is None
        on = autologin_dropin(recipe('new',False))
        for _ in range(2):                                             # sent again after an unclean end: the same result
            text = apply_dropin(on,'/etc/gdm3/daemon.conf',guest)
            parsed = configparser.ConfigParser(); parsed.optionxform = str; parsed.read_string(text)
            assert dict(parsed['daemon']) == dict(AutomaticLoginEnable='True',AutomaticLogin='inneros',WaylandEnable='true'), text
            assert '#  AutomaticLoginEnable = true\n' in text and '[security]\n' in text
        assert post('new',dict(autologin=True,extra_cmdline='x'*300))[0] == 204
        assert 'leaves no room to change automatic login' in recipe('new',False)
        assert 'cmdline.extra='+'x'*300+'\n' in recipe('new',True)
        assert post('new',dict(autologin=False,extra_cmdline='quiet'))[0] == 204
        assert 'autologin' not in json.loads((root/'configs/new.yaml').read_text())['user']
        assert 'cmdline.extra=quiet systemd.set_credential_binary=' in recipe('new',True)
        text = apply_dropin(autologin_dropin(recipe('new',True)),'/etc/gdm3/daemon.conf',guest)
        assert text == stock.replace('[daemon]\n','[daemon]\nAutomaticLoginEnable=False\n')

        kde = '/etc/sddm.conf.d/kde_settings.conf'                     # the file does not exist until something sets it
        assert autologin_dropin(recipe('new-kodi',True)) is None
        text = apply_dropin(autologin_dropin(recipe('new-kodi',False)),kde,guest)
        assert sorted(text.split()) == ['Session=plasma.desktop','User=inneros','[Autologin]'] and text.startswith('[Autologin]\n')
        (guest/kde.lstrip('/')).write_text(text+'Relogin=false\n\n[Theme]\nCurrent=breeze\n')
        assert post('new-kodi',dict(autologin=False))[0] == 204
        text = apply_dropin(autologin_dropin(recipe('new-kodi',True)),kde,guest)
        assert sorted(text.split()) == ['Current=breeze','Relogin=false','Session=','User=','[Autologin]','[Theme]'], text


def part_sizes(gib, stripe, part=8, count=None):
    # part: the largest part file in GiB, 8 (every layout before disk_stripe_v2) or 2; count: the part count itself, when the budget made the parts bigger
    count = count or max(8,(gib+part-1)//part)
    base, extra = divmod(gib*GIB//stripe,count)
    return [(base+(i<extra))*stripe for i in range(count)]


def check_set(directory, gib, stripe, prefix='part', part=8, count=None):
    parts = [directory/f'{prefix}-{i}.img' for i in range(len(part_sizes(gib,stripe,part,count)))]
    assert {p.name for p in directory.glob('*.img')} == {p.name for p in parts}
    assert [p.stat().st_size for p in parts] == part_sizes(gib,stripe,part,count)
    return parts


def set_recipe(gib, stripe, parts):
    return f'{gib*GIB}/{stripe}@' + '|'.join(map(str,parts))


def stage_swap(directory, gib, stripe, part=8):
    directory.mkdir()
    layout = dict(bytes=gib*GIB,stripe=stripe)
    if len(part_sizes(gib,stripe,part)) != len(part_sizes(gib,stripe)): layout['part'] = part*GIB   # recorded only when it changes the part count
    (directory/'layout.json').write_text(json.dumps(layout))
    for i,size in enumerate(part_sizes(gib,stripe,part)):
        with (directory/f'stripe-{i}.img').open('wb') as f: f.truncate(size)


@contextmanager
def manager(exe, root, port):
    proc = subprocess.Popen([exe,'--root',str(root)],stderr=subprocess.PIPE)
    try:
        wait_port(port,proc)
        yield
        assert request(LOCAL,port,'/api/upgrade','POST',{},**HEAD)[0] == 202
        assert proc.wait(timeout=2) == 0
    finally:
        if proc.poll() is None: proc.kill(); proc.wait()


def check_striped_storage(exe, session_helper, images):
    with tempfile.TemporaryDirectory(prefix='inos-stripe-') as tmp:
        root = Path(tmp)
        with socket.socket() as s: s.bind((LOCAL,0)); port=s.getsockname()[1]
        (root/'manager.yaml').write_text(json.dumps(dict(config(root,port),swap_gib=1,cpus='all',
            mesa_cache='installer-cold')))
        features = root/'component-features.json'
        supported = ['disk_stripe_v1']
        features.write_text(json.dumps(dict(core=supported,frontend=[])))
        old_swap = root/'swap.img'
        with old_swap.open('wb') as f: f.truncate(GIB)
        script(root/'bin/loader.elf',LOADER)
        script(root/'native/bin/ps5wl-compositor.elf',INSTALLER)
        legacy = root/'disks/legacy'
        legacy.mkdir(parents=True)
        (root/'configs').mkdir()
        (root/'state').mkdir()
        legacy_cfg = root/'configs/legacy.yaml'
        legacy_cfg.write_text(json.dumps(install_config(root,'legacy',1)))
        (root/'state/legacy.json').write_text('{"state":"complete"}')
        with (legacy/'root.img').open('wb') as f:
            for at in (0, STRIPE-12, 8*STRIPE-12, GIB-40):
                f.seek(at); f.write(b'written across stripes or at disk end')
            f.truncate(GIB)
        original = sparse_hash(legacy/'root.img')
        status = lambda: json.loads(request(LOCAL,port,'/api/status')[2])
        post = lambda url, body={}: request(LOCAL,port,url,'POST',body,**HEAD)
        recipe = lambda cfg=legacy_cfg, cap=True, gib=1: subprocess.check_output(
            [session_helper,'recipe',str(root),str(cfg),str(cap).lower(),str(gib),'run'],text=True)
        with manager(exe,root,port):
            assert status()['stripe_ok'] is False
            assert f'disk.1={old_swap}:swap\n' in recipe(cap=False)
            assert 'swap.zswap' not in recipe(cap=False)                 # zswap is off unless the setting asks for it
            assert 'net.merge_loopback' not in recipe(cap=False)         # so is sharing the PS5's localhost
            off = legacy_cfg.read_text()
            shared_cfg = json.loads(off)
            shared_cfg['boot']['share_localhost'] = True
            legacy_cfg.write_text(json.dumps(shared_cfg))
            assert 'net.merge_loopback=1\n' in recipe(cap=False)
            legacy_cfg.write_text(off)
            for value in (True, False):
                env = {**os.environ, **({'RECIPE_ZSWAP':'1'} if value else {})}
                out = subprocess.check_output([session_helper,'recipe',str(root),str(legacy_cfg),'false','1','run'],text=True,env=env)
                assert ('swap.zswap=1\n' in out) is value
            assert post('/api/installs/legacy/convert')[0] == 409
        features.write_text(json.dumps(dict(core=supported,frontend=supported)))
        try:
            with manager(exe,root,port):
                assert status()['stripe_ok'] is True
                assert old_swap.exists() and f'disk.1={old_swap}:swap\n' in recipe()
                for bad in (1.5, -1, 1 << 33):
                    assert post(SWAP_API,{'swap_gib':bad})[0] == 400
                assert post(SWAP_API,{'swap_gib':1})[0] == 204 and not old_swap.exists()
                swaps = check_set(root/'swap',1,STRIPE,'stripe')
                assert not reports_allocation(root) or all(p.stat().st_blocks*512 >= p.stat().st_size for p in swaps)
                assert f'disk.1={set_recipe(1,STRIPE,swaps)}:swap:stripe1\n' in recipe()
                assert 'do not support striped swap' in recipe(cap=False)
                with swaps[0].open('r+b') as f: f.truncate(GIB//8-1)
                assert 'Shared swap image is not accessible' in recipe()
                with swaps[0].open('r+b') as f: f.truncate(GIB//8)
                assert post(SWAP_API,{'swap_gib':(1 << 33)-1})[0] == 409
                assert (root/'swap').is_dir() and not (root/'swap.new').exists()
                (root/'core/lkl-core-ps5.blob').write_bytes(struct.pack('<8sHHI80x32s',b'PS5BLB1',1,1,128,bytes(range(32))))
                (root/'installer/provisioner.squashfs').write_bytes(b'fixture')
                (root/'installer/profiles.json').write_text('{"profiles":{"debian":{"minimum_disk_gib":2}}}')
                for size in (64,100,128):
                    check_create(root,port,images,f'new-{size}','debian',2,size=size)

                cfg_path = root/'configs/new-64.yaml'
                cfg = json.loads(cfg_path.read_text())
                cfg['storage']['root_sets'][0]['stripe'] = STRIPE  # an existing 64 KiB install: same part sizes, different mapping
                cfg_path.write_text(json.dumps(cfg))
                sets = root/'disks/new-64/root'
                first = check_set(sets/'set-0',64,STRIPE)
                inodes = [p.stat().st_ino for p in first]
                orphan = sets/'set-1.new'
                orphan.mkdir()
                (orphan/'part-0.img').write_bytes(b'interrupted grow')
                grow = post('/api/installs/new-64/grow',{'add_gib':20})
                assert grow[0] == 204, grow
                assert not orphan.exists() and [p.stat().st_ino for p in first] == inodes
                second = check_set(sets/'set-1',20,MIB)
                mixed = set_recipe(64,STRIPE,first) + '+' + set_recipe(20,MIB,second)
                assert f'disk.0={mixed}:grow:stripe1\n' in recipe(cfg_path)
                assert 'do not support striped root disks' in recipe(cfg_path,cap=False)
                with second[0].open('r+b') as f: f.truncate(1)
                assert 'Striped root disk is not accessible' in recipe(cfg_path)

                interrupted = legacy/'root.new/set-0'
                interrupted.mkdir(parents=True)
                (interrupted/'part-0.img').write_bytes(b'incomplete')
                assert f'disk.0={legacy}/root.img:grow\n' in recipe()
                converted = post('/api/installs/legacy/convert')
                assert converted[0] == 204, converted
                assert not interrupted.exists() and not (legacy/'root.img').exists()
                parts = check_set(legacy/'root/set-0',1,MIB)
                assert f'disk.0={set_recipe(1,MIB,parts)}:grow:stripe1\n' in recipe()
                code,_,payload = request(LOCAL,port,'/api/installs/legacy/export')
                assert code == 200
                conn = http.client.HTTPConnection(LOCAL,port,timeout=3)
                try:
                    conn.request('POST','/api/import',payload,{'Content-Type':'application/gzip',**HEAD})
                    reply = conn.getresponse()
                    assert reply.status == 201
                    saved = json.loads(reply.read())['id']
                finally:
                    conn.close()
                imported = root/'disks'/saved
                assert not (imported/'root.img').exists()
                check_set(imported/'root/set-0',1,STRIPE)
                code,_,payload = request(LOCAL,port,f'/api/installs/{saved}/export')
                assert code == 200
                with tempfile.TemporaryDirectory() as unpack:
                    subprocess.run(['tar','-xzf','-','-C',unpack],input=payload,check=True)
                    assert sparse_hash(Path(unpack)/'root.img') == original
                    assert 'root_sets' not in json.loads((Path(unpack)/'config.yaml').read_text())['storage']
                assert post(f'/api/installs/{saved}/delete')[0] == 204 and not imported.exists()
        finally:
            if (root/'loader.pid').exists(): os.kill(int((root/'loader.pid').read_text()),signal.SIGTERM)

        # No intent: a partial stage is ignored and removed, not published.
        (root/'swap.new').mkdir()
        (root/'swap.new/stripe-0.img').touch()
        with manager(exe,root,port):
            assert not (root/'swap.new').exists()
            check_set(root/'swap',1,STRIPE,'stripe')

        # Durable intent: finish a resize interrupted after moving swap to swap.old.
        (root/'swap').rename(root/'swap.old')
        stage_swap(root/'swap.new',100,MIB)
        (root/'swap.pending').write_text('{"gib":100,"striped":true}')
        features.write_text(json.dumps(dict(core=[],frontend=supported)))
        # Keep a legacy root to isolate the swap capability check.
        legacy_cfg.write_text(json.dumps(install_config(root,'legacy',1)))
        (legacy/'root.img').write_bytes(b'legacy')
        with manager(exe,root,port):
            assert status()['stripe_ok'] is False and status()['swap_gib'] == 100
            assert not any(root.glob('swap.*'))
            parts = check_set(root/'swap',100,MIB,'stripe')
            assert [p.stat().st_size//MIB for p in parts] == [7877]*12+[7876]
            assert f'disk.1={set_recipe(100,MIB,parts)}:swap:stripe1\n' in recipe(gib=100)
            assert 'do not support striped swap' in recipe(cap=False,gib=100)
            assert post(SWAP_API,{'swap_gib':0})[0] == 204 and not (root/'swap').exists()


def check_small_parts(exe, session_helper, images):
    """disk_stripe_v2: new layouts use parts of at most 2 GiB, existing ones (no "part" in the layout) keep booting, and a 2 GiB layout is refused without v2."""
    with tempfile.TemporaryDirectory(prefix='inos-parts-') as tmp:
        root = Path(tmp)
        with socket.socket() as s: s.bind((LOCAL,0)); port=s.getsockname()[1]
        (root/'manager.yaml').write_text(json.dumps(dict(config(root,port),swap_gib=0,cpus='all',mesa_cache='installer-cold')))
        features = root/'component-features.json'
        v1, v2 = ['disk_stripe_v1'], ['disk_stripe_v1','disk_stripe_v2']
        features.write_text(json.dumps(dict(core=v1,frontend=v1)))
        script(root/'bin/loader.elf',LOADER)
        script(root/'native/bin/ps5wl-compositor.elf',INSTALLER)
        for d in ('configs','state','installer','core'): (root/d).mkdir(exist_ok=True)
        (root/'core/lkl-core-ps5.blob').write_bytes(struct.pack('<8sHHI80x32s',b'PS5BLB1',1,1,128,bytes(range(32))))
        (root/'installer/provisioner.squashfs').write_bytes(b'fixture')
        (root/'installer/profiles.json').write_text('{"profiles":{"debian":{"minimum_disk_gib":2}}}')
        status = lambda: json.loads(request(LOCAL,port,'/api/status')[2])
        post = lambda url, body={}: request(LOCAL,port,url,'POST',body,**HEAD)
        recipe = lambda cfg, cap='true', gib=0: subprocess.check_output(
            [session_helper,'recipe',str(root),str(cfg),cap,str(gib),'run'],text=True)
        sets_of = lambda ident: json.loads((root/f'configs/{ident}.yaml').read_text())['storage']['root_sets']
        try:
            with manager(exe,root,port):                  # components without v2: the old layout, no "part"
                assert status()['stripe_ok'] is True and status()['stripe2_ok'] is False
                for ident in ('old-40','keep-40'):
                    check_create(root,port,images,ident,'debian',2,size=40)
                    assert len(sets_of(ident)) == 1 and 'part' not in sets_of(ident)[0]
                check_set(root/'disks/old-40/root/set-0',40,MIB)                    # 8 parts of 5 GiB
            features.write_text(json.dumps(dict(core=v2,frontend=v2)))
            with manager(exe,root,port):                  # v2 in both components: new layouts use 2 GiB parts
                assert status()['stripe2_ok'] is True
                old, keep = root/'configs/old-40.yaml', root/'configs/keep-40.yaml'
                parts = check_set(root/'disks/old-40/root/set-0',40,MIB)
                assert f'disk.0={set_recipe(40,MIB,parts)}:grow:stripe1\n' in recipe(old)      # an existing install boots as it is
                check_create(root,port,images,'new-40','debian',2,size=40,part=2)
                layout = sets_of('new-40')[0]
                assert layout['bytes'] == 40*GIB and layout['part'] == 2*GIB
                new_parts = check_set(root/'disks/new-40/root/set-0',40,MIB,part=2)
                assert len(new_parts) == 20 and all(p.stat().st_blocks <= 1 for p in new_parts)
                assert f'disk.0={set_recipe(40,MIB,new_parts)}:grow:stripe1\n' in recipe(root/'configs/new-40.yaml')
                check_create(root,port,images,'new-12','debian',2,size=12,part=2)   # the part count would not change: the layout stays the old one
                assert 'part' not in sets_of('new-12')[0] and len(list((root/'disks/new-12/root/set-0').glob('*.img'))) == 8
                grow = post('/api/installs/old-40/grow',{'add_gib':20})             # an old install grows by a 2 GiB-part set
                assert grow[0] == 204, grow
                sets = sets_of('old-40')
                assert 'part' not in sets[0] and sets[1]['part'] == 2*GIB
                second = check_set(root/'disks/old-40/root/set-1',20,MIB,part=2)
                assert len(second) == 10
                assert f'disk.0={set_recipe(40,MIB,parts)}+{set_recipe(20,MIB,second)}:grow:stripe1\n' in recipe(old)
                code,_,payload = request(LOCAL,port,'/api/installs/new-40/export')       # an archive holds one logical root.img whatever the layout
                assert code == 200
                conn = http.client.HTTPConnection(LOCAL,port,timeout=5)
                try:
                    conn.request('POST','/api/import',payload,{'Content-Type':'application/gzip',**HEAD})
                    reply = conn.getresponse()
                    assert reply.status == 201
                    saved = json.loads(reply.read())['id']
                finally:
                    conn.close()
                assert sets_of(saved)[0]['part'] == 2*GIB
                check_set(root/'disks'/saved/'root/set-0',40,MIB,part=2)
                # components that have striped disks but not v2: the old layouts boot, the 2 GiB ones are refused
                keep_parts = check_set(root/'disks/keep-40/root/set-0',40,MIB)
                assert f'disk.0={set_recipe(40,MIB,keep_parts)}:grow:stripe1\n' in recipe(keep,'v1',0)
                for name in ('new-40','old-40'):
                    assert '2 GiB part files' in recipe(root/f'configs/{name}.yaml','v1',0)
                # shared swap made with 2 GiB parts: 9 files, the layout records it
                stage_swap(root/'swap',17,MIB,part=2)
                assert json.loads((root/'swap/layout.json').read_text())['part'] == 2*GIB

                # a 320 GiB root: 160 parts of 2 GiB would pass the BFS map cache's 128 files (and wedged every host write), so the parts are bigger: 96 files of ~3.3 GiB, then 12 GiB of swap fits
                check_create(root,port,images,'big-320','debian',2,size=320,count=96)
                big = sets_of('big-320')
                assert len(big) == 1 and 3*GIB < big[0]['part'] < 4*GIB and (big[0]['part']*96 >= 320*GIB)
                big_parts = check_set(root/'disks/big-320/root/set-0',320,MIB,count=96)
                code,_,body = request(LOCAL,port,'/api/installs','POST',dict(id='too-big',name='New',hostname='tb',username='inneros',password='SecretPassword',profile='debian',
                                      location='internal',disk_gib=800,packages=[]),**HEAD)
                assert code != 202 and 'part files' in (body.decode() if isinstance(body,bytes) else body), (code,body)   # 800 GiB needs 100 files even as 8 GiB parts
                assert not (root/'disks/too-big').exists()
                grow = post('/api/installs/big-320/grow',{'add_gib':20})                # 96 + 8 = the 104 root files allowed
                assert grow[0] == 204, grow
                assert len(sets_of('big-320')) == 2 and 'part' not in sets_of('big-320')[1]      # 8 parts is also the old layout's count for 20 GiB: recorded as the old layout
                assert len(list((root/'disks/big-320/root/set-1').glob('*.img'))) == 8
                grow = post('/api/installs/big-320/grow',{'add_gib':1})
                gbody = grow[2].decode() if isinstance(grow[2],bytes) else grow[2]
                assert grow[0] != 204 and 'part files' in gbody, grow
                swaps = check_set(root/'swap',17,MIB,'stripe',part=2)
                assert len(swaps) == 9
                assert f'disk.1={set_recipe(17,MIB,swaps)}:swap:stripe1\n' in recipe(keep,'true',17)    # boots with v2
                assert 'Shared swap uses 2 GiB part files' in recipe(keep,'v1',17)
                assert 'do not support striped' in recipe(keep,'false',17)
                # the install that wedged pf197: a 320 GiB root made as 160 parts of 2 GiB (BFS keeps map caches for 128 files): the session refuses it up front
                wide = root/'disks/wide'
                (wide/'root/set-0').mkdir(parents=True)
                for i,size in enumerate(part_sizes(320,MIB,count=160)):
                    with (wide/f'root/set-0/part-{i}.img').open('wb') as f: f.truncate(size)
                cfg = json.loads((root/'configs/new-40.yaml').read_text())
                cfg['storage'].update(dir=str(wide),disk_gib=320,root_sets=[dict(bytes=320*GIB,stripe=MIB,part=2*GIB)])
                (root/'configs/wide.yaml').write_text(json.dumps(cfg))
                refused = recipe(root/'configs/wide.yaml','true',17)                      # 160 root files + 9 swap files
                assert '169 part files' in refused and 'limit is 120' in refused, refused
                # 320 GiB root (96 files) plus 17 GiB swap (9 files) is 105, under the limit: boots
                big_cfg = root/'configs/big-320.yaml'
                assert 'disk.0=' in recipe(big_cfg,'true',17) and 'part files' not in recipe(big_cfg,'true',17)
        finally:
            if (root/'loader.pid').exists(): os.kill(int((root/'loader.pid').read_text()),signal.SIGTERM)


def main(exe, helper, images, session_helper):
    for pwd, salt in [('Hello world!', 'saltstring'),('a'*129,'0123456789ABCDEF'),('other','./')]:
        host = subprocess.check_output(['openssl','passwd','-6','-salt',salt,pwd],text=True).strip()
        assert subprocess.check_output([helper,'hash',pwd,salt],text=True).strip()==host
    check_migration(exe)
    check_striped_storage(exe,session_helper,images)
    check_small_parts(exe,session_helper,images)
    with tempfile.TemporaryDirectory(prefix='inos-') as tmp:
        root = Path(tmp)
        with socket.socket() as s: s.bind((LOCAL,0)); port=s.getsockname()[1]
        (root/'manager.yaml').write_text(json.dumps(dict(config(root,port),cpus='all',mesa_cache='installer-cold')))
        script(root/'bin/loader.elf',LOADER); script(root/'native/bin/ps5wl-compositor.elf',INSTALLER)
        proc = subprocess.Popen([exe,'--root',tmp],stderr=subprocess.PIPE)
        try:
            wait_port(port,proc)
            enable_swap(root,port)
            (root/'core/lkl-core-ps5.blob').write_bytes(struct.pack('<8sHHI80x32s',b'PS5BLB1',1,1,128,bytes(range(32))))
            (root/'installer/provisioner.squashfs').write_bytes(b'fixture')
            profiles = {name:{'minimum_disk_gib':40} for name in ('arch','kodi','retroarch')}
            profiles['debian'] = {'minimum_disk_gib':24,'autologin_config':'/etc/gdm3/daemon.conf'}
            profiles['kodi']['autologin_config'] = '/etc/sddm.conf.d/kde_settings.conf'
            (root/'installer/profiles.json').write_text(json.dumps({'profiles':profiles}))
            code, _, body = request(LOCAL,port,'/api/profiles')
            assert code == 200 and json.loads(body) == profiles
            check_create(root,port,images,'new-arch','arch',40)
            check_create(root,port,images,'new-kodi','kodi',40,autologin=True)
            check_create(root,port,images,'new-retroarch','retroarch',40,autologin=False)
            data = check_create(root,port,images,'new','debian',24)
            check_autologin(root,port,session_helper)
            d = root/'disks/new'
            c=json.loads((root/'configs/new.yaml').read_text()); c['distro']['profile']='bazzite'
            test=root/'bz.json'; test.write_text(json.dumps(c))
            boot=dict(method='ostree',root='/ostree/deploy/inneros/deploy/abc.0',var='/ostree/deploy/inneros/var',
                      options='rw ostree=/ostree/boot.1/inneros/abc/0 quiet')
            bz=dict(schema_version=1,state='complete',profile='bazzite',config_sha256=hashlib.sha256(data).hexdigest(),
                    os_release={'ID':'bazzite'},boot=boot)
            (d/'result.raw').write_bytes(b'INNEROS-RESULT-RAW 1 20\n{}')
            subprocess.run([helper,'result',str(test),'failed'],check=True)
            raw_file(d/'result.raw','INNEROS-RESULT-RAW',bz)
            x=subprocess.check_output([helper,'result',str(test),'complete'],text=True)
            assert 'ostree=/ostree/boot.1/inneros/abc/0\nnewroot=/newroot\n' in x and x.count('xmount.')==7
            assert x.splitlines()[2].endswith('.ostree.cfs|erofs|/cfsroot-lower|ro')
            assert '0x100|0|/root||/newroot/sysroot|\n' in x
            assert 'xmount.5=0x100|0|/root/boot||/newroot/boot|\n' in x
            assert x.endswith('xmount.6=0x400|0|tmpfs|tmpfs|/newroot/run|mode=0755\n')
            raw_file(d/'result.raw','INNEROS-RESULT-RAW',dict(bz,config_sha256='0'*64))
            subprocess.run([helper,'result',str(test),'failed'],check=True)
            check_archive(root,port)
            assert request(LOCAL,port,'/api/upgrade','POST',{},**HEAD)[0]==202
            assert proc.wait(timeout=2)==0
        finally:
            if proc.poll() is None: proc.kill(); proc.wait()
            if (root/'loader.pid').exists(): os.kill(int((root/'loader.pid').read_text()),signal.SIGTERM)


if __name__=='__main__': main(sys.argv[1],sys.argv[2],Path(sys.argv[3]),sys.argv[4])
