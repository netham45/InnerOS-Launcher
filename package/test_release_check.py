# SPDX-License-Identifier: GPL-3.0-or-later
"""The publish step's own command, run as release.yml runs it."""
import json
from pathlib import Path
import subprocess
import sys
import tempfile

from release_check import SOURCES

GATE = Path(__file__).resolve().parent / 'release_check.py'
COMMITS = {'kernel': 'a' * 40, 'frontend': 'b' * 40, 'launcher': 'c' * 40, 'usbipd': 'd' * 40}


def main():
    passing = dict(format=1, date='2026-01-01T00:00:00Z', result='pass', checks={'games_gpu': 'pass', 'relaunch': 'pass'},
                   **COMMITS)
    with tempfile.TemporaryDirectory() as tmp:
        contents, result = Path(tmp, 'bundle-contents.json'), Path(tmp, 'release-check.json')
        contents.write_text(json.dumps({'resources': [
            {'path': path, 'commit': COMMITS[source]} for path, source in SOURCES.items()
        ] + [{'path': 'component-features.json'}]}))

        def gate(text, *options):
            result.unlink(missing_ok=True)
            if text is not None:
                result.write_text(text)
            return subprocess.run([sys.executable, '-B', GATE, result, contents, *options],
                                  capture_output=True, text=True, timeout=10)

        def refused(value, reason):
            run = gate(value if value is None or isinstance(value, str) else json.dumps(value))
            assert run.returncode == 1 and reason in run.stderr, (reason, run)

        run = gate(json.dumps(passing))
        assert run.returncode == 0, run
        refused(None, 'no release-check result')
        refused('', 'no release-check result')
        refused('Pin releases for v0.1.0\n', 'no release-check result')  # a lightweight tag's commit message
        refused(dict(passing, result='fail', checks=dict(passing['checks'], games_gpu='fail')), 'check games_gpu: fail')
        refused(dict(passing, result='none'), "'none', not a pass")
        refused(dict(passing, checks=dict(passing['checks'], relaunch='none')), 'check relaunch: none')
        refused(dict(passing, checks={}), 'names no checks')
        for source in COMMITS:
            refused(dict(passing, **{source: 'e' * 40}), f'{source}: checked')
        refused(dict(passing, launcher=None), 'launcher: checked None')
        # Every bundle of the release is judged.
        other = Path(tmp, 'release-bundle-contents.json')
        other.write_text(contents.read_text().replace(COMMITS['kernel'], 'e' * 40))
        run = gate(json.dumps(passing), other)
        assert run.returncode == 1 and f'is from {"e" * 40}' in run.stderr, run
        other.write_text(contents.read_text())
        assert gate(json.dumps(passing), other).returncode == 0

        # A test build publishes a refused result, says what is refused, and only where the publish step asks for it.
        failed = dict(passing, result='fail', checks=dict(passing['checks'], games_gpu='fail'), launcher='e' * 40,
                      seen={'games_gpu': 'slowest_buffer_ms is 272'})
        message = f'Test build\n\nNot checked on a console.\n\nRelease check result:\n{json.dumps(failed)}\n'
        refused(message, 'no release-check result')  # without --test-build
        out = Path(tmp, 'test-build')
        run = gate(message, '--test-build', out)
        assert run.returncode == 0, run
        notes = (out / 'notes.md').read_text()
        for line in ('Not checked on a console.', 'check games_gpu: fail', 'slowest_buffer_ms is 272', 'launcher: checked'):
            assert line in notes, (line, notes)
        assert json.loads((out / 'release-check.json').read_text()) == failed
        # Neither another message nor one without a result becomes a test build.
        for text, reason in ((json.dumps(failed), 'not a pass'),
                             (message.replace('Test build', 'Release', 1), 'no release-check result'),
                             ('Test build\n\nRelease check result:\n{}\n', 'needs a release-check result')):
            run = gate(text, '--test-build', Path(tmp, 'other'))
            assert run.returncode == 1 and reason in run.stderr and not Path(tmp, 'other').exists(), (reason, run)
        # usbipd is optional in a bundle: without it there is no commit to match.
        contents.write_text(json.dumps({'resources': [
            {'path': path, 'commit': COMMITS[source]} for path, source in SOURCES.items() if source != 'usbipd']}))
        run = gate(json.dumps(dict(passing, usbipd=None)))
        assert run.returncode == 0, run
    print('release check gate: passed')


if __name__ == '__main__':
    main()
