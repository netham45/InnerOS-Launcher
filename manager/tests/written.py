#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Session recipe and the 'written' sidecar (manager/src/session.c written_line, prealloc.c): the recipe names a root disk's sidecar only when it describes the image files as they are, and
refuses to launch a disk whose sidecar is unusable (BFS reads blocks that were allocated and never written as errors, so such a disk must not boot without its map).
The sidecar format is the core's (core/dev/dev_blk_file.c "The 'written' sidecar"); it is written here independently of prealloc.c, with zlib's crc32."""
import json, os, struct, subprocess, sys, tempfile, zlib
from pathlib import Path

BLOCK = 65536
GIB = 1 << 30


def side_image(parts, complete=()):
    """parts: [(ino, size)]. Header block, then two bits per block (all unwritten)."""
    off = BLOCK
    woff = []
    for _, size in parts:
        woff.append(off)
        off += ((size + BLOCK - 1) // BLOCK + 31) // 32 * 8
    total = (off + BLOCK - 1) // BLOCK * BLOCK
    hdr_len = 64 + 48 * len(parts)
    img = bytearray(total)
    img[0:8] = b'INOSWRT1'
    struct.pack_into('<IIII', img, 8, 1, 0, len(parts), BLOCK)       # version, crc (below), nparts, block_bytes
    struct.pack_into('<QII', img, 24, total, hdr_len, 0)
    for i, (ino, size) in enumerate(parts):
        struct.pack_into('<QQQQII', img, 64 + 48 * i, ino, size, (size + BLOCK - 1) // BLOCK, woff[i], 1 if i in complete else 0, 0)
    crc = zlib.crc32(bytes(img[0:12]) + b'\0\0\0\0' + bytes(img[16:hdr_len])) & 0xffffffff
    struct.pack_into('<I', img, 12, crc)
    return bytes(img)


def recipe(helper, root, cfg, written_ok=True):
    env = dict(os.environ)
    if written_ok:
        env['INNEROS_TEST_WRITTEN_OK'] = '1'
    return subprocess.check_output([helper, 'recipe', str(root), str(cfg), 'false', '0', 'run'], text=True, env=env)


def main(helper):
    with tempfile.TemporaryDirectory(prefix='inos-') as tmp:
        root = Path(tmp)
        (root / 'native/bin').mkdir(parents=True)
        (root / 'native/bin/ps5wl-compositor.elf').write_bytes(b'x')
        disk = root / 'disks/w'
        disk.mkdir(parents=True)
        image = disk / 'root.img'
        with image.open('wb') as f:
            f.truncate(GIB)
        cfg = root / 'w.json'
        cfg.write_text(json.dumps(dict(
            schema=1, id='w', name='w', distro=dict(profile='debian', release=None, packages=[]), hostname='w', timezone='Etc/UTC',
            user=dict(name='u', admin=True, ssh_authorized_keys=[]), storage=dict(location='internal', dir=str(disk), disk_gib=1),
            memory=dict(system_ram_gib=5, vram_mib=4096), boot=dict(extra_cmdline='', root_part=0, root_opts=''), dashboard=dict(title_id=None))))
        side = disk / 'root.written'
        fresh = disk / 'root.written.new'

        out = recipe(helper, root, cfg)
        assert 'written' not in out and f'disk.0={image}:grow' in out                    # no sidecar: the recipe is what it always was

        good = side_image([(image.stat().st_ino, GIB)], complete={0})
        side.write_bytes(good)
        out = recipe(helper, root, cfg)
        lines = out.splitlines()
        i = next(k for k, l in enumerate(lines) if l.startswith('disk.0='))
        assert lines[i + 1] == f'disk.0.written={side}', out                             # right after the disk it describes

        out = recipe(helper, root, cfg, written_ok=False)                                # preallocated, but the components cannot use the map: refuse
        assert 'disk_written_v1' in out and 'disk.0=' not in out, out

        torn = bytearray(good); torn[70] ^= 1                                            # a torn header: the checksum fails
        side.write_bytes(bytes(torn))
        out = recipe(helper, root, cfg)
        assert 'does not match its image files' in out and 'disk.0=' not in out, out

        side.write_bytes(good)                                                           # the part replaced by another file of the same size
        old = disk / 'root.old'
        image.rename(old)
        with image.open('wb') as f:
            f.truncate(GIB)
        out = recipe(helper, root, cfg)
        assert 'does not match its image files' in out and 'disk.0=' not in out, out
        image.unlink(); old.rename(image)

        side.write_bytes(b'junk')                                                        # a staged successor (a grow that did not finish its last rename) is adopted
        fresh.write_bytes(good)
        out = recipe(helper, root, cfg)
        assert f'disk.0.written={side}' in out and not fresh.exists() and side.read_bytes() == good, out
    print('written sidecar recipe tests ok')


if __name__ == '__main__':
    main(sys.argv[1])
