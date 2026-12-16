# SPDX-License-Identifier: GPL-3.0-or-later
"""Host smoke test of the prealloc probe harness (-E emulation; the BFS ioctls only exist on the PS5)."""
from pathlib import Path
import subprocess
import sys
import tempfile


def run(*args):
    return subprocess.run([sys.argv[1], *map(str, args)], capture_output=True, text=True, timeout=30)


with tempfile.TemporaryDirectory(prefix='inos-prealloc-') as tmp:
    root = Path(tmp)
    # No arguments and no args file: usage, exit 2, nothing touched.
    p = run()
    assert p.returncode == 2 and 'Nothing was run' in p.stderr, p.stderr
    assert not any(root.iterdir())
    p = run(root, 'priv')
    assert p.returncode == 0 and 'priv probe 0x801066a3' in p.stdout, p.stdout
    p = run(root, 'bogus')
    assert p.returncode != 0 and 'unknown command' in p.stderr and not any(root.iterdir()), p.stderr
    p = run(root, 'fill', '-E', '-w', 1, '-g', 1, '-X', 2)
    assert p.returncode == 0 and 'fill: mode=hole' in p.stdout, p.stdout
    image = root / 'pp-0.img'
    assert image.stat().st_size == 1 << 30
    p = run(root, 'verify', '-E', '-w', 1)
    # verify exits 1 when st_blocks < size, which a compressing host file system (ZFS) reports for zeros.
    assert 'size=1073741824' in p.stdout and 'eio_blocks=0' in p.stdout and 'nonzero_1MiB_chunks=0' in p.stdout, p.stdout
    assert run(root, 'clean').returncode == 0 and not image.exists()
