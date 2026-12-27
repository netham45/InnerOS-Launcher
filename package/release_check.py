# SPDX-License-Identifier: GPL-3.0-or-later
"""Refuse to publish bundles without a release-check pass for exactly their sources.

A release has one bundle per build profile, both of the same commits.

The result is release-check.json, written by the release check (InnerOS-Kernel testbed/desktop/check.py).
The commits are compared with bundle-contents.json, which names what was actually packaged.

A test build is the one exception, and only the publish step's --test-build allows it. Its message is
"Test build", what the publisher says about it, and the line "Release check result:" followed by a result of
format 1, whatever that says: the release is named a test build and its notes list everything refused.
"""
import argparse
import json
from pathlib import Path
import sys

SOURCES = {
    'core/lkl-core-ps5.blob': 'kernel',
    'bin/loader.elf': 'kernel',
    'native/bin/ps5wl-compositor.elf': 'frontend',
    'bin/inneros-manager.elf': 'launcher',
    'bin/usbipd.elf': 'usbipd',
}
# A bundle built without its pin has no usbipd, and then nothing of it to check.
OPTIONAL = {'bin/usbipd.elf'}
PROFILES = '`inneros-launcher.elf` records profiling data. `inneros-launcher-release.elf` is the same build without any profiling.'
TEST_BUILD = 'Test build'
ATTACHED = '\nRelease check result:\n'


def refusals(result, *bundles):
    """Why this result does not allow publishing these bundles; empty if it does."""
    if not isinstance(result, dict) or result.get('format') != 1:
        return ['not a release-check result of format 1']
    why = []
    if result.get('result') != 'pass':
        why.append(f'the result is {result.get("result")!r}, not a pass')
    # The release check owns the list of ids and writes all of them, "none" for what it did not judge.
    checks = result.get('checks')
    if not isinstance(checks, dict) or not checks:
        why.append('the result names no checks')
    else:
        why += [f'check {name}: {said}' for name, said in checks.items() if said != 'pass']
    for contents in bundles:
        commits = {entry['path']: entry['commit'] for entry in contents['resources'] if 'commit' in entry}
        for path, source in SOURCES.items():
            if path in OPTIONAL and path not in commits:
                continue
            if result.get(source) != commits[path]:
                why.append(f'{source}: checked {result.get(source)}, but {path} is from {commits[path]}')
    return list(dict.fromkeys(why))


def test_notes(said, result, *bundles):
    """The release notes of a test build: the publisher's words and everything the lock refuses."""
    why = refusals(result, *bundles)
    checks, seen = result['checks'], result.get('seen', {})
    notes = [said, '', PROFILES, '', f'Release check of {result.get("date")} on the {result.get("profile", "profiled")} build, attached as release-check.json.']
    if why:
        notes += ['The release lock refuses this build:', *(f'- {line}' for line in why)]
    for name, verdict in checks.items():
        if verdict == 'fail' and name in seen:
            measured = ''.join(c for c in seen[name] if c.isprintable())[:400]
            notes += ['', f'`{name}` measured: `{measured}`']
    return '\n'.join(notes) + '\n'


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('result', type=Path, help="release-check.json, or a test build's message")
    p.add_argument('contents', type=Path, nargs='+', help='bundle-contents.json of each build to publish')
    p.add_argument('--test-build', type=Path, metavar='DIR',
                   help="for a test build's message, write notes.md and release-check.json here and allow it")
    args = p.parse_args()
    try:
        message = args.result.read_text()
        head, _, attached = message.partition(ATTACHED)
        first, _, said = head.partition('\n')
        test = args.test_build and first == TEST_BUILD and attached
        result = json.loads(attached if test else message)
    except (OSError, ValueError) as error:
        sys.exit(f'Not publishing: no release-check result: {error}')
    bundles = [json.loads(path.read_bytes()) for path in args.contents]
    if test:
        if not (isinstance(result, dict) and result.get('format') == 1
                and isinstance(result.get('checks'), dict) and result['checks']):
            sys.exit('Not publishing: a test build needs a release-check result of format 1 that names its checks')
        args.test_build.mkdir()
        (args.test_build / 'release-check.json').write_text(attached)
        notes = test_notes(said.strip(), result, *bundles)
        (args.test_build / 'notes.md').write_text(notes)
        print(f'Publishing as a test build:\n{notes}')
        return
    if why := refusals(result, *bundles):
        sys.exit('\n'.join(['Not publishing:', *why]))
    print(f'Release check of {result.get("date")} passed for these sources.')


if __name__ == '__main__':
    main()
