# SPDX-License-Identifier: GPL-3.0-or-later
import hashlib
import json
from pathlib import Path
import struct
import subprocess
import sys
import tarfile
import tempfile

BASE = 0xffffffff9bc50000
TEXT = 2*4096
IMAGE = 4*4096
PAGE = 4096


def check_success(path):
    with tarfile.open(path) as tar:
        assert tar.getnames() == ['kernel/kernel.elf', 'kernel/layout.json']
        assert all(m.mode == 0o600 for m in tar)
        layout = json.load(tar.extractfile('kernel/layout.json'))
        assert layout['firmware'] == '0x10600006'
        assert layout['source'] == 'core/fw/last-layout.json'
        assert layout['base'] == f'0x{BASE:016x}'
        elf = tar.extractfile('kernel/kernel.elf')
        assert tar.getmember('kernel/kernel.elf').size == PAGE + IMAGE
        header = elf.read(PAGE)
        eh = struct.unpack_from('<16sHHIQQQIHHHHHH', header)
        assert eh[0] == b'\x7fELF\x02\x01\x01' + bytes(9)
        assert eh[1:4] == (4, 62, 1) and eh[5] == 64 and eh[8] == 64
        assert eh[9:11] == (56, 2)
        assert header[176:] == bytes(PAGE-176)
        for index, (name, start, end, flags) in enumerate((('text', 0, TEXT, 5),
                                                            ('data', TEXT, IMAGE, 6))):
            ph = struct.unpack_from('<IIQQQQQQ', header, 64 + index*56)
            assert ph == (1, flags, PAGE+start, BASE+start, 0, end-start, end-start, PAGE)
            segment = layout['segments'][name]
            assert segment['vaddr'] == f'0x{BASE+start:016x}'
            assert segment['size'] == end-start
            digest = hashlib.sha256()
            for offset in range(start, end, PAGE):
                data = elf.read(PAGE)
                if offset == 2*PAGE:
                    expected = bytearray(bytes([(offset // PAGE) & 255])*PAGE)
                    expected[32:76] = b'r222754/releases/10.60 Jan 16 2025 02:17:16\0'
                    assert data == expected
                else:
                    assert data == bytes([(offset // PAGE) & 255])*PAGE
                digest.update(data)
            assert digest.hexdigest() == segment['sha256']
        assert not elf.read(1)


def check_error(path, has_elf, address=None, source=None):
    with tarfile.open(path) as tar:
        names = tar.getnames()
        assert names == (['kernel/kernel.elf', 'kernel/error.json'] if has_elf
                         else ['kernel/kernel.elf', 'kernel/layout.json', 'kernel/error.json'])
        record = json.load(tar.extractfile('kernel/error.json'))
        assert record['firmware'] in ('0x10600006', '0xdead0000')
        if address:
            assert record['address'] == f'0x{address:016x}'
        else:
            assert 'address' not in record
            layout = json.load(tar.extractfile('kernel/layout.json'))
            assert layout['source'] == source
            assert list(layout['segments']) == ['text']
            assert layout['segments']['text']['size'] == IMAGE
            header = tar.extractfile('kernel/kernel.elf').read(PAGE)
            assert struct.unpack_from('<H', header, 56)[0] == 1
        assert record['error']


def check_mapped(path):
    with tarfile.open(path) as tar:
        assert tar.getnames() == ['kernel/kernel.elf', 'kernel/layout.json']
        layout = json.load(tar.extractfile('kernel/layout.json'))
        assert layout['source'] == 'core/fw/last-layout.json (mapped fallback)'
        assert layout['segments']['text']['size'] == TEXT
        assert layout['segments']['data']['size'] == IMAGE-TEXT


if __name__ == '__main__':
    with tempfile.TemporaryDirectory(prefix='diag-kernel-') as tmp:
        fixtures = Path(__file__).parent/'fixtures'
        subprocess.run([sys.argv[1], tmp, 'fake', str(fixtures/'last-layout.json'),
                        str(fixtures/'last-layout-unbounded.json')], check=True)
        paths = [Path(tmp)/f'fake-{i}.tar' for i in range(7)]
        check_success(paths[0])
        check_error(paths[1], True, BASE+3*PAGE)
        check_error(paths[2], False, source='readable-text-probe')
        check_error(paths[3], False, source='readable-text-probe')
        check_mapped(paths[4])
        check_error(paths[5], False, source='readable-text-probe')
        check_error(paths[6], False, source='readable-text-probe')
    print('Kernel ELF, matched/mismatched/missing/null layout, SHA-256, and page bounds passed')
