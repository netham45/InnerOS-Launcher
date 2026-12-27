# SPDX-License-Identifier: GPL-3.0-or-later
"""Package release artifacts, never build upstream components here.

--profile release makes the launcher without profiling (InnerOS-Kernel docs/BUILD_PROFILES.md): the same pins, but the core and the frontend are
those releases' "release-" files. The other components have no profiling in them and are the same in both launchers.
"""
import argparse
import binascii
from functools import partial
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import ssl
import struct
import subprocess
import sys
import tempfile
import urllib.error
import urllib.parse
import urllib.request
import zlib

sys.path.insert(0, str(Path(__file__).resolve().parent))  # also when imported as package.build
import no_reboot

ROOT = Path(__file__).resolve().parent.parent
FILE = re.compile(r'[A-Za-z0-9][A-Za-z0-9_.+-]{0,127}', re.ASCII)
REPO = re.compile(r'[A-Za-z0-9][-A-Za-z0-9]*/[A-Za-z0-9][-A-Za-z0-9_.]*', re.ASCII)
ASSETS = {
    'core': ('core.manifest.json', {'lkl-core-ps5.blob': 'core/lkl-core-ps5.blob'}),
    'loader': ('loader.manifest.json', {'loader.elf': 'bin/loader.elf', 'discover.elf': 'bin/discover.elf'}),
    'frontend': ('frontend.manifest.json', {
        'ps5wl-compositor.elf': 'native/bin/ps5wl-compositor.elf',
        **{name: 'native/lib/' + name for name in ('libvulkan.so.1', 'libEGL.so.1', 'libGL.so.1', 'libgallium-26.2.0.so')},
    }),
    'provisioner': ('provisioner.manifest.json', {
        'provisioner.squashfs': 'installer/provisioner.squashfs', 'profiles.json': 'installer/profiles.json',
    }),
    'usbipd': ('usbipd.manifest.json', {'usbipd.elf': 'bin/usbipd.elf'}),
}
# Bundled only when pinned: a null or absent pin builds a launcher without it.
OPTIONAL = {'usbipd'}
# Components built once per profile; the launcher of each profile and what it is called.
PROFILED = {'core', 'frontend'}
LAUNCHERS = {'profiled': 'inneros-launcher.elf', 'release': 'inneros-launcher-release.elf'}
PRIVATE_REPOS = {'netham45/inneros-kernel', 'netham45/inneros-images'}
REDIRECTS = {'objects.githubusercontent.com', 'release-assets.githubusercontent.com'}
MANIFEST_LIMIT = 1048576


def validate_url(url, hosts):
    parsed = urllib.parse.urlsplit(url)
    if (parsed.scheme != 'https' or parsed.hostname not in hosts or parsed.port is not None or
            parsed.username is not None or parsed.password is not None or parsed.fragment):
        raise ValueError(f'Refused non-GitHub HTTPS URL: {url}')
    return parsed


class ReleaseRedirect(urllib.request.HTTPRedirectHandler):
    def redirect_request(self, req, fp, code, msg, headers, newurl):
        validate_url(newurl, REDIRECTS)
        return super().redirect_request(req, fp, code, msg, headers, newurl)


def download(url, output, limit, exact):
    parsed = validate_url(url, {'github.com'})
    if parsed.query:
        raise ValueError('Unexpected query in initial release URL')
    opener = urllib.request.build_opener(ReleaseRedirect(), urllib.request.HTTPSHandler(context=ssl.create_default_context()))
    with opener.open(url, timeout=30) as response:
        validate_url(response.geturl(), {'github.com'} | REDIRECTS)
        copy_asset(response, output, limit, exact)


def copy_asset(source, output, limit, exact):
    fd, path = tempfile.mkstemp(prefix=output.name+'.new.', dir=output.parent)
    tmp = Path(path)
    size = 0
    try:
        with os.fdopen(fd,'wb') as f:
            while True:
                block = source.read(min(1024 * 1024, limit - size + 1))
                if not block:
                    break
                size += len(block)
                if size > limit:
                    raise ValueError(f'{output.name}: exceeds asset size {limit}')
                f.write(block)
        if (exact and size != limit) or not size:
            raise ValueError(f'{output.name}: wrong asset size {size}, expected {limit}')
        tmp.replace(output)
    finally:
        tmp.unlink(missing_ok=True)


def fetch(repo, tag, name, output, limit, exact, fixture):
    if not FILE.fullmatch(name):
        raise ValueError(f'Invalid asset name: {name}')
    url = f'https://github.com/{repo}/releases/download/{tag}/{urllib.parse.quote(name)}'
    if fixture is None:
        download(url, output, limit, exact)
    else:
        with (fixture / repo / tag / name).open('rb') as source:
            copy_asset(source, output, limit, exact)


def private_release(repo, tag, token):
    base = f'https://api.github.com/repos/{repo}/releases'
    opener = urllib.request.build_opener(ReleaseRedirect(), urllib.request.HTTPSHandler(context=ssl.create_default_context()))

    def request(path, accept):
        req = urllib.request.Request(f'{base}/{path}', headers={'Accept': accept})
        # A presigned asset URL needs no GitHub credential.
        req.add_unredirected_header('Authorization', f'Bearer {token}')
        return opener.open(req, timeout=30)

    with request(f'tags/{tag}', 'application/vnd.github+json') as response:
        assets = {asset['name']: asset['id'] for asset in json.load(response)['assets']}

    def fetch_asset(name, output, limit, exact):
        if name not in assets:
            raise ValueError(f'{repo}@{tag}: missing release asset {name}')
        with request(f'assets/{assets[name]:d}', 'application/octet-stream') as response:
            copy_asset(response, output, limit, exact)

    return fetch_asset


def pinned_resources(pins, downloads, fixture, profile='profiled'):
    if not isinstance(pins, dict) or not set(ASSETS) - OPTIONAL <= set(pins) <= set(ASSETS):
        raise ValueError('Expected the core, loader, frontend and provisioner pins, and optionally usbipd')
    # Don't propagate the download credential to compiler subprocesses.
    token = os.environ.pop('INNEROS_KERNEL_TOKEN', '') if fixture is None else ''
    private = {}
    features = {}
    for group, (manifest, required) in ASSETS.items():
        pin = pins.get(group)
        if pin is None and group in OPTIONAL:
            continue
        if not isinstance(pin, dict) or set(pin) != {'repo', 'tag'}:
            raise ValueError(f'{group}: pin must contain only repo and tag')
        repo, tag = pin['repo'], pin['tag']
        if not isinstance(repo, str) or not REPO.fullmatch(repo) or not isinstance(tag, str) or not FILE.fullmatch(tag):
            raise ValueError(f'{group}: invalid GitHub repo or release tag')
        if token and repo.casefold() in PRIVATE_REPOS:
            key = (repo, tag)
            if key not in private:
                private[key] = private_release(repo, tag, token)
            fetch_asset = private[key]
        else:
            fetch_asset = partial(fetch, repo, tag, fixture=fixture)
        directory = downloads / group
        directory.mkdir(parents=True, exist_ok=True)
        manifest_path = directory / manifest
        prefix = 'release-' if profile == 'release' and group in PROFILED else ''
        fetch_asset(prefix + manifest, manifest_path, MANIFEST_LIMIT, False)
        contents = json.loads(manifest_path.read_bytes())
        if not isinstance(contents, dict) or not isinstance(contents.get('repo'), str) or contents['repo'].casefold() != repo.casefold():
            raise ValueError(f'{manifest}: repo mismatch')
        commit = contents.get('commit')
        if not isinstance(commit, str) or not re.fullmatch('[0-9a-f]{40}', commit) or not isinstance(contents.get('files'), list):
            raise ValueError(f'{manifest}: missing commit or files')
        if group in PROFILED:
            # a component from before the profiles is a profiled one
            if contents.get('profile', 'profiled') != profile:
                raise ValueError(f'{manifest}: a {contents.get("profile")} build in a {profile} launcher')
            enabled = contents.get('features', [])
            if not isinstance(enabled, list) or not all(isinstance(f, str) for f in enabled):
                raise ValueError(f'{manifest}: expected a list of feature names')
            features[group] = enabled
        files = {}
        for entry in contents['files']:
            if not isinstance(entry, dict) or not isinstance(entry.get('name'), str) or not FILE.fullmatch(entry['name']):
                raise ValueError(f'{manifest}: invalid asset name')
            name, size = entry['name'], entry.get('size')
            if type(size) is not int or size <= 0 or size >= 2**31 or name in files:
                raise ValueError(f'{manifest}: invalid asset size or duplicate name: {name}')
            files[name] = size
        for name, dest in required.items():
            if name not in files:
                raise ValueError(f'{manifest}: missing runtime asset {name}')
            local = directory / name
            fetch_asset(prefix + name, local, files[name], True)
            yield local, dict(name=name, path=dest, size=files[name], repo=repo, tag=tag, commit=commit)
    local = downloads / 'component-features.json'
    local.write_text(json.dumps(features) + '\n', encoding='utf-8')
    yield local, dict(name=local.name, path=local.name, size=local.stat().st_size)


def png_icon(path):
    # Small original title art: a prompt and cursor on a solid canvas.
    def chunk(kind, data):
        return struct.pack('!I', len(data)) + kind + data + struct.pack('!I', binascii.crc32(kind + data))
    size = 512
    bg, fg = b'\x16\x22\x32', b'\x86\xe1\xfc'
    raw = bytearray()
    for y in range(size):
        raw.append(0)
        for x in range(size):
            prompt = (156 <= x <= 250 and 156 <= y <= 356 and abs((250 - x) - abs(y - 256)) < 21)
            cursor = 276 <= x <= 375 and 309 <= y <= 332
            raw.extend(fg if prompt or cursor else bg)
    path.write_bytes(b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('!IIBBBBB', size, size, 8, 2, 0, 0, 0)) +
                     chunk(b'IDAT', zlib.compress(raw, 9)) + chunk(b'IEND', b''))


def tile_resources(directory):
    fallback = directory / 'icon0.png'
    png_icon(fallback)
    yield fallback, 'assets/icon0.png'
    for tile in ('inneros', 'debian', 'ubuntu', 'kubuntu', 'fedora', 'bazzite'):
        name = f'{tile}.png'
        yield ROOT / 'assets/tiles/ps5' / name, f'assets/{name}'


def local_resources(directory, tag, commit):
    ps5 = ROOT / 'build/ps5'
    (directory / 'autostart.txt').touch()
    for file, dest in ((ps5 / 'inneros-manager.elf', 'bin/inneros-manager.elf'),
                       (ps5 / 'close.elf', 'bin/close.elf'),
                       (directory / 'autostart.txt', 'native/autostart.txt'),
                       *tile_resources(directory)):
        yield file, dict(name=file.name, path=dest, size=file.stat().st_size,
                         repo='netham45/InnerOS-Launcher', tag=tag, commit=commit)


def version_resource(directory, resources, profile):
    """Record only exact component identities, not upstream build inputs or URLs."""
    by_path = {meta['path']: meta for _, meta in resources}
    paths = dict(launcher='bin/inneros-manager.elf', kernel='core/lkl-core-ps5.blob',
                 loader='bin/loader.elf', frontend='native/bin/ps5wl-compositor.elf',
                 images='installer/provisioner.squashfs')
    if 'bin/usbipd.elf' in by_path:
        paths['usbipd'] = 'bin/usbipd.elf'
    versions = {component: {field: by_path[path][field] for field in ('repo', 'tag', 'commit')}
                for component, path in paths.items()}
    sdk = json.loads((ROOT / 'configs/sdk.lock.json').read_bytes())
    versions['payload_sdk'] = {field: sdk[field] for field in ('name', 'tag')}
    versions['profile'] = profile
    file = directory / 'bundle-versions.json'
    file.write_text(json.dumps(versions, indent=2) + '\n', encoding='utf-8')
    return file, dict(by_path[paths['launcher']], name=file.name, path=file.name, size=file.stat().st_size)


def file_sha256(path):
    digest = hashlib.sha256()
    with path.open('rb') as source:
        for block in iter(lambda: source.read(1024 * 1024), b''):
            digest.update(block)
    return digest.hexdigest()


def emit_table(path, items, profile='profiled'):
    lines = ['/* Generated by package/build.py. */', '#include "bundle.h"']
    table = []
    for i, (file, meta) in enumerate(items):
        symbol = f'inneros_resource_{i}'
        asm_path = json.dumps(str(file.resolve()))
        assembly = (f'.pushsection .rodata.inneros_assets,"a",@progbits\n'
                    f'.global {symbol}, {symbol}_end\n.hidden {symbol}, {symbol}_end\n'
                    f'{symbol}:\n.incbin {asm_path}\n{symbol}_end:\n.popsection\n')
        lines.append(f'__asm__({json.dumps(assembly)});')
        lines.append(f'extern const unsigned char {symbol}[], {symbol}_end[];')
        mode = '0755' if meta['name'].endswith('.elf') else '0644'
        table.append(f'  {{{json.dumps(meta["path"])}, {symbol}, {symbol}_end, {mode}, {json.dumps(meta["sha256"])}}},')
    tags = {meta['path']: meta.get('tag', '') for _, meta in items}
    paths = {'launcher': 'bin/inneros-manager.elf', 'core': 'core/lkl-core-ps5.blob',
             'loader': 'bin/loader.elf', 'frontend': 'native/bin/ps5wl-compositor.elf',
             'images': 'installer/provisioner.squashfs'}
    build_tags = ' '.join([f'profile={profile}', *(f'{name}={tags.get(resource, "")}' for name, resource in paths.items())])
    lines.extend([f'const char bundle_build_tags[] = {json.dumps(build_tags)};',
                  'const Resource resources[] = {', *table, '  {0}', '};'])
    path.write_text('\n'.join(lines) + '\n', encoding='utf-8')


def main(argv=None):
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--pins', type=Path, default=ROOT / 'deps/pins.json')
    p.add_argument('--out', type=Path, default=ROOT / 'build/package')
    p.add_argument('--tag', help='Launcher release tag for informational manifest')
    p.add_argument('--profile', choices=LAUNCHERS, default='profiled', help='release: the launcher without profiling')
    p.add_argument('--dry-run', action='store_true', help='fetch and stage pinned resources without compiling')
    p.add_argument('--fixture-dir', type=Path, help='local stub GitHub release tree, only for dry runs')
    args = p.parse_args(argv)
    if args.fixture_dir and not args.dry_run:
        p.error('--fixture-dir requires --dry-run')
    destination = args.out.resolve()
    destination.mkdir(parents=True, exist_ok=True)
    generated = destination / 'resources.c'
    resources = list(pinned_resources(json.loads(args.pins.read_bytes()), destination / 'downloads', args.fixture_dir, args.profile))
    if not args.dry_run:
        subprocess.run(['bash', 'package/cross.sh'], cwd=ROOT, check=True)
        subprocess.run(['make', f'LAUNCHER_VERSION={args.tag or "unknown"}', 'ps5-manager'], cwd=ROOT, check=True)
        commit = subprocess.check_output(['git', 'rev-parse', 'HEAD'], cwd=ROOT, text=True).strip()
        resources.extend(local_resources(destination, args.tag, commit))
        resources.append(version_resource(destination, resources, args.profile))
    no_reboot.check(file for file, _ in resources)
    resources = [(file, dict(meta, sha256=file_sha256(file))) for file, meta in resources]
    receipt = dict(profile=args.profile, resources=[meta for _, meta in resources])
    manifest = destination / 'bundle-contents.json'
    manifest.write_text(json.dumps(receipt, indent=2) + '\n', encoding='utf-8')
    resources.append((manifest, dict(name=manifest.name, path=manifest.name, size=manifest.stat().st_size,
                                     sha256=file_sha256(manifest))))
    emit_table(generated, resources, args.profile)
    if not args.dry_run:
        subprocess.run(['make', f'LAUNCHER_VERSION={args.tag or "unknown"}', f'BUNDLE_TABLE={generated}', 'ps5-bundle'], cwd=ROOT, check=True)
        shutil.copyfile(ROOT / 'build/ps5/inneros-launcher.elf', destination / LAUNCHERS[args.profile])


if __name__ == '__main__':
    try:
        main()
    except (ValueError, OSError, subprocess.CalledProcessError) as error:
        sys.exit(f'Package failed: {error}')
