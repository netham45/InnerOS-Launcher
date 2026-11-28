# SPDX-License-Identifier: GPL-3.0-or-later
from pathlib import Path
import subprocess
import sys
import tempfile

with tempfile.TemporaryDirectory(prefix='inos-probe-') as tmp:
    parent = Path(tmp)
    protected = parent/'protected'
    protected.write_text('outside the probe')
    root = parent/'probe'
    p = subprocess.run([sys.argv[1],str(root)],capture_output=True,text=True,timeout=4)
    assert p.returncode == 0, p.stderr
    for line in ('mount path=', 'sparse size=1073741824 st_blocks=', 'SEEK_DATA offset=',
                 'posix_fallocate size=1073741824 result=0', 'AF_UNIX bind/listen/connect/accept OK', 'EXIT 0'):
        assert line in p.stderr, p.stderr
    assert list(parent.iterdir()) == [protected] and protected.read_text() == 'outside the probe'
    root.mkdir()
    (root/'sock').symlink_to(parent,target_is_directory=True)
    p = subprocess.run([sys.argv[1],str(root)],capture_output=True,text=True,timeout=4)
    assert p.returncode == 1 and 'EXIT 1' in p.stderr and (root/'sock').is_symlink()
    assert {f.name for f in parent.iterdir()} == {'protected','probe'}
