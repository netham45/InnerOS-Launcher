# SPDX-License-Identifier: GPL-3.0-or-later
import errno
import hashlib
import http.client
import json
import os
from pathlib import Path
import random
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
INSTALLER = '''import hashlib, json, os
from pathlib import Path
s = dict(line.split('=',1) for line in Path(os.environ['PS5WL_SESSION_CONFIG']).read_text().splitlines())
assert s['root.fstype'] == 'squashfs' and s['disk.0'].endswith('provisioner.squashfs:ro')
assert s['disk.1'].endswith('config.raw:ro') and s['disk.2'].endswith('root.img') and s['disk.3'].endswith('result.raw')
assert s['cmdline.extra']=='inneros.config_raw=/dev/vdb inneros.result_raw=/dev/vdd'
header, raw = Path(s['disk.1'][:-3]).read_bytes().split(b'\\n',1)
raw = raw[:int(header.rsplit(b' ',1)[1])]
result = json.dumps(dict(schema_version=1,state='complete',profile='debian',config_sha256=hashlib.sha256(raw).hexdigest(),
 os_release={'ID':'debian'},boot=dict(method='direct',root='/',init='/sbin/init'))).encode()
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


def check_archive(exe, root, port):
    folder = root/'disks/sparse'; folder.mkdir()
    rf = folder/'root.img'; rand = random.Random(5)
    with rf.open('wb') as f:
        f.truncate(8*GIB)
        for off in (0, 2*GIB, 3*GIB, 8*GIB-4096):
            f.seek(off); f.write(rand.randbytes(4096))
    c = dict(schema=1,id='sparse',name='Sparse demo',distro=dict(profile='debian',release=None,packages=[]),
             hostname='demo',timezone='Etc/UTC',user=dict(name='inneros',admin=True,ssh_authorized_keys=[]),
             storage=dict(location='internal',dir=str(folder),disk_gib=8,swap_gib=0),
             memory=dict(system_ram_gib=5,vram_mib=4096),boot=dict(extra_cmdline='',root_part=0,root_opts=''),
             network=dict(ssh_forward=False),dashboard=dict(title_id=None))
    (root/'configs/sparse.yaml').write_text(json.dumps(c)); (root/'state/sparse.json').write_text('{"state":"complete"}')
    status, h, payload = request(LOCAL,port,'/api/installs/sparse/export')
    assert status==200 and h['Content-Type']=='application/gzip' and abs(len(payload)-rf.stat().st_blocks*512)<2048, (status,len(payload))
    p = subprocess.run(['tar','-tzf','-'],input=payload,capture_output=True,check=True)
    assert p.stdout.splitlines() == [b'config.yaml',b'state.json',b'root.img']
    def upload(data):
        with_request = http.client.HTTPConnection(LOCAL,port,timeout=3)
        try:
            with_request.request('POST','/api/import',data,{'Content-Type':'application/gzip',**HEAD})
            r=with_request.getresponse(); return r.status,json.loads(r.read())
        finally: with_request.close()
    assert upload(payload[:-2])[0] == 400
    assert upload(payload+b'x')[0] == 400
    assert not list((root/'disks').glob('.import*'))
    code, o = upload(payload)
    assert code==201 and o['id']!='sparse', (code,o)
    imported=root/'disks'/o['id']/'root.img'
    assert imported.stat().st_size == rf.stat().st_size and sparse_hash(rf)==sparse_hash(imported)
    edit=dict(name='Grown',swap_gib=0,system_ram_gib=6,vram_mib=4608,extra_cmdline='test=1',ssh_forward=True)
    api = '/api/installs/'+o['id']
    yaml = root/'configs'/f"{o['id']}.yaml"
    before = json.loads(yaml.read_text())
    boot = (root/'run/boot.json').read_bytes()
    assert request(LOCAL,port,'/api/installs')[0] == 200
    assert request(LOCAL,port,api+'/grow')[0] == 200
    status = json.loads(request(LOCAL,port,'/api/status')[2])
    assert not status['busy'] and status['phase'] == 'idle' and 'operation' not in status
    assert (root/'run/boot.json').read_bytes() == boot
    rename = dict(edit,name='Renamed',system_ram_gib=5,vram_mib=4096,extra_cmdline='',ssh_forward=False)
    assert request(LOCAL,port,api+'/edit','POST',rename,**HEAD)[0]==204
    assert json.loads(yaml.read_text()) == dict(before,name='Renamed')
    assert request(LOCAL,port,api+'/edit','POST',dict(edit,vram_mib=4610),**HEAD)[0]==409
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
    assert edited['storage']['disk_gib'] == 9 and edited['memory'] == dict(system_ram_gib=6,vram_mib=4608)
    assert edited['boot']['extra_cmdline'] == 'test=1' and edited['network']['ssh_forward'] is True
    swap = imported.with_name('swap.img')
    stage = swap.with_name('swap.img.new')
    stage.touch()
    with_swap = dict(edit,swap_gib=1)
    code, _, body = request(LOCAL,port,api+'/edit','POST',with_swap,**HEAD)
    assert code == 409 and f'allocate swap image (errno {errno.EEXIST})' in json.loads(body)['error']
    assert f"Install {o['id']} edit: Could not allocate swap image (errno {errno.EEXIST})" in (root/'logs/manager.log').read_text()
    assert not swap.exists() and json.loads(yaml.read_text()) == edited
    stage.unlink()
    assert request(LOCAL,port,api+'/edit','POST',with_swap,**HEAD)[0]==204
    assert swap.stat().st_size == GIB and swap.stat().st_blocks * 512 >= GIB
    assert json.loads(yaml.read_text())['storage']['swap_gib'] == 1
    assert request(LOCAL,port,api+'/edit','POST',edit,**HEAD)[0]==204
    assert not list(swap.parent.glob('swap.img*')) and json.loads(yaml.read_text()) == edited
    assert imported.stat().st_size == 9*GIB
    assert request(LOCAL,port,api+'/delete','POST',{},**HEAD)[0]==204 and not imported.exists()


def main(exe, helper, images):
    for pwd, salt in [('Hello world!', 'saltstring'),('a'*129,'0123456789ABCDEF'),('other','./')]:
        host = subprocess.check_output(['openssl','passwd','-6','-salt',salt,pwd],text=True).strip()
        assert subprocess.check_output([helper,'hash',pwd,salt],text=True).strip()==host
    with tempfile.TemporaryDirectory(prefix='inos-') as tmp:
        root = Path(tmp)
        with socket.socket() as s: s.bind((LOCAL,0)); port=s.getsockname()[1]
        (root/'manager.yaml').write_text(json.dumps(config(root,port)))
        script(root/'bin/loader.elf',LOADER); script(root/'native/bin/ps5wl-compositor.elf',INSTALLER)
        proc = subprocess.Popen([exe,'--root',tmp],stderr=subprocess.PIPE)
        try:
            wait_port(port,proc)
            (root/'core/lkl-core-ps5.blob').write_bytes(struct.pack('<8sHHI80x32s',b'PS5BLB1',1,1,128,bytes(range(32))))
            (root/'installer/provisioner.squashfs').write_bytes(b'fixture')
            (root/'installer/profiles.json').write_text('{"profiles":{"debian":{"minimum_disk_gib":24}}}')
            form = dict(id='new',name='New',hostname='new',username='inneros',password='SecretPassword',profile='debian',
                        location='internal',disk_gib=24,swap_gib=1,system_ram_gib=5,vram_mib=4096,packages=['htop','curl'])
            assert request(LOCAL,port,'/api/installs','POST',dict(form,disk_gib=23),**HEAD)[0]==409
            assert request(LOCAL,port,'/api/installs','POST',form,**HEAD)[0]==202
            state=root/'state/new.json'; stop=time.monotonic()+3
            while json.loads(state.read_text())['state']=='pending' and time.monotonic()<stop: time.sleep(.04)
            assert json.loads(state.read_text())['state']=='complete', state.read_text()
            d=root/'disks/new'
            assert (d/'root.img').stat().st_size==24*GIB and (d/'root.img').stat().st_blocks==0
            assert (d/'swap.img').stat().st_size==GIB and (d/'swap.img').stat().st_blocks*512>=GIB
            data=verify_config(d/'config.raw',images); assert b'SecretPassword' not in (root/'configs/new.yaml').read_bytes()
            assert (d/'result.raw').stat().st_size==1049088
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
            assert 'ostree=/ostree/boot.1/inneros/abc/0\nnewroot=/newroot\n' in x and x.count('xmount.')==5
            assert x.splitlines()[2].endswith('.ostree.cfs|erofs|/cfsroot-lower|ro') and '0x100|0|/root||/newroot/sysroot|' in x
            raw_file(d/'result.raw','INNEROS-RESULT-RAW',dict(bz,config_sha256='0'*64))
            subprocess.run([helper,'result',str(test),'failed'],check=True)
            check_archive(exe,root,port)
            assert request(LOCAL,port,'/api/upgrade','POST',{},**HEAD)[0]==202
            assert proc.wait(timeout=2)==0
        finally:
            if proc.poll() is None: proc.kill(); proc.wait()
            if (root/'loader.pid').exists(): os.kill(int((root/'loader.pid').read_text()),signal.SIGTERM)


if __name__=='__main__': main(sys.argv[1],sys.argv[2],Path(sys.argv[3]))
