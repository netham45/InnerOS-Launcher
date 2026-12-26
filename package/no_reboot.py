# SPDX-License-Identifier: GPL-3.0-or-later
"""InnerOS never tells the user to reboot or restart the PS5: it recovers, or says what failed and offers another try. Fails on any text that does.

Checks the launcher's own sources and documents (package/test.py) and every file that goes into the bundle, so also the strings in the frontend, the loader and the core
(package/build.py). Extra files or directories, such as checkouts of the other repositories, can be named on the command line."""
from pathlib import Path
import re
import sys

ROOT = Path(__file__).resolve().parents[1]
VERB = rb'(?:re-?boot|re-?start|power[ -]?cycle|switch off|turn off|shut down)'
THING = rb'(?:PS5|PlayStation|console)'
DEMAND = re.compile(rb'\b' + VERB + rb'(?:ing)?\W+(?:the |your |this )?' + THING + rb'\b(?![\'\xe2]| (?:memory|log|output))|\b' + THING + rb' (?:must|has to|needs to|should) be ' +
                    rb'(?:rebooted|restarted|switched off|turned off)|\breboot (?:is )?(?:required|needed|advised)\b', re.I)
SKIP = {'.git', 'build', '__pycache__', 'node_modules', 'vendor'}
# Upstream Linux's own log lines, in the core: nothing shows them to the user. Only these, whole, with their log level.
LINUX_LOG = (b'\x011Fixing recursive fault but reboot is needed!',
             b'\x016IPv6: Loaded, but administratively disabled, reboot required to enable')


def find(path):
    """The demands in one file, with the text around them."""
    data = path.read_bytes()
    for match in DEMAND.finditer(data):
        start = max(data.rfind(b'\n', 0, match.start()), data.rfind(b'\0', 0, match.start()), match.start() - 120) + 1
        text = re.split(rb'[\n\0]', data[start:match.end() + 80])[0]
        if text in LINUX_LOG:
            continue
        yield f'{path}: {text.decode("utf-8", "replace")}'


def files(root):
    if root.is_file():
        return [root]
    return [p for p in sorted(root.rglob('*')) if p.is_file() and not p.is_symlink() and not SKIP & set(p.relative_to(root).parts)]


def check(paths):
    own = {Path(__file__).resolve().with_name(name) for name in ('no_reboot.py', 'test.py')}      # they quote what they look for
    found = [text for path in paths if path.resolve() not in own for text in find(path)]
    if found:
        raise ValueError('Text tells the user to reboot or restart the PS5:\n' + '\n'.join(found))


if __name__ == '__main__':
    try:
        check([file for name in sys.argv[1:] or [ROOT] for file in files(Path(name))])
    except ValueError as error:
        sys.exit(str(error))
