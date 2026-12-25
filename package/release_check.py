# SPDX-License-Identifier: GPL-3.0-or-later
"""Refuse to publish a bundle without a release-check pass for exactly its sources.

The result is release-check.json, written by the release check (InnerOS-Kernel testbed/desktop/check.py).
The commits are compared with bundle-contents.json, which names what was actually packaged.
"""
import argparse
import json
from pathlib import Path
import sys

# Every one must say "pass": a check that was left out does not count.
CHECKS = (
    'buffers_refused', 'gl_commands', 'games_gpu', 'framebuffers', 'queue_moves', 'memory_freed', 'queue_empty',
    'picture', 'cursor', 'programs_start', 'black_screen', 'crashes', 'guest_memory', 'halt', 'compositor',
    'kernel_quiet', 'logins', 'relaunch',
)
SOURCES = {
    'core/lkl-core-ps5.blob': 'kernel',
    'bin/loader.elf': 'kernel',
    'native/bin/ps5wl-compositor.elf': 'frontend',
    'bin/inneros-manager.elf': 'launcher',
}


def refusals(result, contents):
    """Why this result does not allow publishing this bundle; empty if it does."""
    if not isinstance(result, dict) or result.get('format') != 1:
        return ['not a release-check result of format 1']
    why = []
    if result.get('result') != 'pass':
        why.append(f'the result is {result.get("result")!r}, not a pass')
    checks = result.get('checks')
    checks = checks if isinstance(checks, dict) else {}
    why += [f'check {name}: {checks.get(name, "missing")}'
            for name in dict.fromkeys((*CHECKS, *checks)) if checks.get(name) != 'pass']
    commits = {entry['path']: entry['commit'] for entry in contents['resources'] if 'commit' in entry}
    for path, source in SOURCES.items():
        if result.get(source) != commits[path]:
            why.append(f'{source}: checked {result.get(source)}, but {path} is from {commits[path]}')
    return why


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('result', type=Path, help='release-check.json')
    p.add_argument('contents', type=Path, help='bundle-contents.json of the build to publish')
    args = p.parse_args()
    try:
        result = json.loads(args.result.read_bytes())
    except (OSError, ValueError) as error:
        sys.exit(f'Not publishing: no release-check result: {error}')
    if why := refusals(result, json.loads(args.contents.read_bytes())):
        sys.exit('\n'.join(['Not publishing:', *why]))
    print(f'Release check of {result.get("date")} passed for these sources.')


if __name__ == '__main__':
    main()
