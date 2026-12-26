#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Host-side v1 Tunix package archives and a local, content-addressed cache."""

import argparse
import fcntl
from functools import cached_property
import hashlib
import io
import json
import operator
import os
from pathlib import Path, PurePosixPath
import re
import shutil
import subprocess
import sys
import tarfile
import tempfile

FORMAT = 1
TOKEN = re.compile(r'[a-z0-9][a-z0-9+_.-]*')
VERSION = re.compile(r'[0-9][A-Za-z0-9.+_~-]*')
SHA256 = re.compile(r'[0-9a-f]{64}')


def json_bytes(value):
    return (json.dumps(value, sort_keys=True, separators=(',', ':')) + '\n').encode()


def key(value):
    return hashlib.sha256(json_bytes(value)).hexdigest()


def file_hash(path):
    with path.open('rb') as data:
        return hashlib.file_digest(data, 'sha256').hexdigest()


def identity(recipe):
    """The recipe schema version is independent of the packaged version."""
    version = recipe.get('package_version', '0')
    revision = recipe.get('package_revision', 0)
    epoch = recipe.get('package_epoch', 0)
    if (not isinstance(version, str) or not VERSION.fullmatch(version)
            or any(type(number) is not int or not 0 <= number <= 0x7fffffff
                   for number in (epoch, revision))):
        raise ValueError('invalid package version for ' + recipe['name'])
    return dict(name=recipe['name'], package_version=version,
                package_revision=revision, package_epoch=epoch)


# Parse individual comparisons separately from the range and choice syntax.
RELATION = re.compile(r'([a-z0-9][a-z0-9+_.-]*)(?:(>=|<=|=|<|>)((?:[0-9]+:)?[0-9][A-Za-z0-9.+_~-]*))?')


def relation(text):
    match = RELATION.fullmatch(text) if isinstance(text, str) else None
    if not match or len(match[1]) >= 129 or len(match[3] or '') >= 300:
        raise ValueError(f'invalid dependency relation: {text!r}')
    return match.groups()


def _segments(version):
    """RPM-style ordering used by the guest solver. Tilde precedes even EOF."""
    for part in re.findall(r'~|[0-9]+|[A-Za-z]+', version):
        if part == '~':
            yield (-1,)
        elif part.isdigit():
            digits = part.lstrip('0')
            yield (2, len(digits), digits)
        else:
            yield (1, part)
    yield (0,)


COMPARE = {'=': operator.eq, '<': operator.lt, '>': operator.gt,
           '<=': operator.le, '>=': operator.ge}


def split_version(version):
    epoch, _, upstream = version.rpartition(':')
    release = re.search(r'-(\d+)$', upstream)
    return (int(epoch or 0), upstream[:release.start()] if release else upstream,
            int(release[1]) if release else None)


def require_version(owner, text, provider):
    """Compare the epoch and upstream version, plus revision when specified."""
    _, op, wanted = relation(text)
    if not op:
        return
    info = identity(provider)
    epoch, upstream, release = split_version(wanted)
    actual = (info['package_epoch'], list(_segments(info['package_version'])))
    required = (epoch, list(_segments(upstream)))
    if release is not None:
        actual += (info['package_revision'],)
        required += (release,)
    if not COMPARE[op](actual, required):
        found = "{package_epoch}:{package_version}-{package_revision}".format(**info)
        raise ValueError(f'{owner} requires {text}, found {found}')


def alternatives(text):
    """An entry is a disjunction of names, each with its own conjunctive bounds."""
    if not isinstance(text, str):
        raise ValueError(f'invalid dependency relation: {text!r}')
    for branch in text.split('|'):
        first, *rest = re.split(r'[ \t]*,[ \t]*', branch.strip(' \t'))
        name, op, version = relation(first)
        bounds = [op + version] if op else []
        for suffix in rest:
            if not op or not suffix.startswith(('<', '>', '=')):
                raise ValueError(f'invalid dependency range: {text}')
            relation(name + suffix)
            bounds.append(suffix)
        yield name, ','.join(bounds)


def providers(records):
    """Index concrete packages and offers. Bare offers carry no implicit version."""
    index = {}
    for name, record in sorted(records.items()):
        index[name] = [(name, record)]
    for name, record in sorted(records.items()):
        seen = {name}
        for offer in record.get('provides', []):
            virtual, op, version = relation(offer)
            if op and op != '=':
                raise ValueError(f'{name}: provides needs an exact version: {offer}')
            identity = None
            if version:
                if virtual in seen:
                    raise ValueError(f'{name}: ambiguous capability version for {virtual}')
                seen.add(virtual)
                epoch, upstream, revision = split_version(version)
                identity = dict(name=virtual, package_version=upstream,
                                package_epoch=epoch, package_revision=revision or 0)
            index.setdefault(virtual, []).append((name, identity))
    return index


def resolve(owner, text, index):
    """Prefer the first eligible alternative, then concrete over virtual offers."""
    failures = []
    for name, bounds in list(alternatives(text)):
        for package, info in index.get(name, ()):
            if bounds:
                if info is None:
                    continue
                try:
                    for bound in bounds.split(','):
                        require_version(owner, name + bound, info)
                except ValueError as error:
                    failures.append(str(error))
                    continue
            return package
    if len(failures) == 1 and '|' not in text and ',' not in text:
        raise ValueError(failures[0])
    detail = ' (' + ', '.join(failures) + ')' if failures else ''
    raise ValueError(f'{owner} requires {text}: no matching provider{detail}')


def check_versions(records):
    """Validate the selected image with no dependency on the current ports tree."""
    index = providers(records)
    for name, record in records.items():
        for text in record.get('runtime_dependencies', []):
            resolve(name, text, index)


def relations(recipe, kind):
    if 'dependencies' in recipe and kind != 'test_dependencies':
        if 'build_dependencies' in recipe or 'runtime_dependencies' in recipe:
            raise ValueError('legacy dependencies cannot be combined with split dependencies')
        kind = 'dependencies'
    values = recipe.get(kind, [])
    if not isinstance(values, list):
        raise ValueError('invalid ' + kind)
    for value in values:
        list(alternatives(value))
    return list(dict.fromkeys(values))


def preferred_names(recipe, kind):
    """First stated names for comparison with legacy cache keys, before selection."""
    return list(dict.fromkeys(next(alternatives(item))[0] for item in relations(recipe, kind)))


def payload_entries(manifest):
    """Validate the complete path graph before interpreting any archive entry."""
    files = manifest['files']
    if not isinstance(files, dict):
        raise ValueError('invalid package file manifest')
    for name, entry in sorted(files.items()):
        path = PurePosixPath(name)
        if (path.is_absolute() or not path.parts or '..' in path.parts or
                name != path.as_posix() or '\x00' in name):
            raise ValueError('invalid package path: ' + name)
        for parent in path.parents:
            if parent != PurePosixPath('.') and files.get(str(parent), {}).get('kind') != 'directory':
                raise ValueError('package parent is not a directory: ' + name)
        if type(entry['mode']) is not int or not 0 <= entry['mode'] <= 0o1777:
            raise ValueError('invalid package mode: ' + name)
        kind = entry['kind']
        if kind == 'link':
            if not entry['target'] or '\x00' in entry['target']:
                raise ValueError('invalid symlink: ' + name)
        elif kind == 'file':
            if not SHA256.fullmatch(entry['sha256']):
                raise ValueError('invalid file hash: ' + name)
            if 'hardlink' in entry:
                target = entry['hardlink']
                origin = files.get(target, {})
                verified = dict(entry)
                del verified['hardlink']
                if target >= name or origin != verified:
                    raise ValueError('invalid package hard link: ' + name)
        elif kind != 'directory':
            raise ValueError('invalid package entry: ' + name)
    return sorted(files.items())


def pack(path, manifest, root):
    data = json_bytes(manifest)
    entries = payload_entries(manifest)
    with path.open('wb') as output, subprocess.Popen(
            ['zstd', '-q', '-3', '-c'], stdin=subprocess.PIPE, stdout=output) as compressor:
        with tarfile.open(fileobj=compressor.stdin, mode='w|', format=tarfile.PAX_FORMAT) as archive:
            info = tarfile.TarInfo('+MANIFEST.json')
            info.size = len(data)
            archive.addfile(info, io.BytesIO(data))
            for name, entry in entries:
                info = tarfile.TarInfo('root/' + name)
                info.mode = entry['mode']
                if entry['kind'] == 'directory':
                    info.type = tarfile.DIRTYPE
                    archive.addfile(info)
                elif entry['kind'] == 'link':
                    info.type = tarfile.SYMTYPE
                    info.linkname = entry['target']
                    archive.addfile(info)
                elif 'hardlink' in entry:
                    info.type = tarfile.LNKTYPE
                    info.linkname = 'root/' + entry['hardlink']
                    archive.addfile(info)
                else:
                    with (root / name).open('rb') as source:
                        info.size = os.fstat(source.fileno()).st_size
                        archive.addfile(info, source)
        compressor.stdin.close()
        if compressor.wait():
            raise ValueError('zstd package compression failed')


def read_manifest(archive):
    header = archive.next()
    if (header is None or header.name != '+MANIFEST.json' or not header.isfile()
            or not 0 < header.size <= 16 * 1024 * 1024):
        raise ValueError('invalid package manifest header')
    manifest = json.load(archive.extractfile(header))
    if manifest['version'] != FORMAT or manifest['format'] != 'tpkg':
        raise ValueError('unsupported package format')
    return manifest


def unpack(path, destination, accept, inventory):
    """Extract into an empty private tree. Manifest links are never followed."""
    with subprocess.Popen(['zstd', '-qdc', '--', str(path)], stdout=subprocess.PIPE) as decompressor:
        try:
            with tarfile.open(fileobj=decompressor.stdout, mode='r|') as archive:
                manifest = read_manifest(archive)
                if not accept(manifest):
                    raise ValueError('package does not match its cache reference')
                root = destination / 'root'
                root.mkdir()
                directories = []
                for name, entry in payload_entries(manifest):
                    member = archive.next()
                    if member is None or member.name != 'root/' + name or member.mode != entry['mode']:
                        raise ValueError('package entry differs from manifest: ' + name)
                    target = root / name
                    kind = entry['kind']
                    if kind == 'directory' and member.isdir():
                        target.mkdir(mode=0o700)
                        directories.append((target, member.mode))
                    elif kind == 'link' and member.issym() and member.linkname == entry['target']:
                        target.symlink_to(entry['target'])
                    elif ('hardlink' in entry and member.islnk()
                          and member.linkname == 'root/' + entry['hardlink']):
                        os.link(root / entry['hardlink'], target)
                    elif kind == 'file' and 'hardlink' not in entry and member.isfile():
                        with target.open('xb') as output:
                            source = archive.extractfile(member)
                            while data := source.read(1024 * 1024):
                                output.write(data)
                        target.chmod(member.mode)
                    else:
                        raise ValueError('package entry type differs from manifest: ' + name)
                if archive.next() is not None:
                    raise ValueError('unlisted package entry')
                for directory, mode in reversed(directories):
                    directory.chmod(mode)
                if inventory(root) != manifest['files']:
                    raise ValueError('restored package payload differs from manifest')
            # Consume tar padding and check that decompression completed.
            while decompressor.stdout.read(1024 * 1024):
                pass
            if decompressor.wait():
                raise ValueError('zstd package decompression failed')
            return manifest
        except BaseException:
            decompressor.kill()
            raise


class Cache:
    def __init__(self, directory):
        self.directory = Path(directory).resolve()

    @cached_property
    def index(self):
        from tpkg_index import Index
        return Index(self)

    def blob(self, digest):
        return self.directory / 'objects' / (digest + '.tpkg')

    def ref(self, kind, digest):
        return self.directory / kind / digest

    def lookup(self, kind, digest):
        reference = self.ref(kind, digest)
        try:
            value = reference.read_text().strip()
        except FileNotFoundError:
            return None
        if not SHA256.fullmatch(value):
            raise ValueError('invalid cache reference: ' + str(reference))
        return value, self.blob(value)

    def publish(self, manifest, root, compatible):
        objects = self.directory / 'objects'
        objects.mkdir(parents=True, exist_ok=True)
        with tempfile.TemporaryDirectory(dir=objects) as temporary:
            archive = Path(temporary) / 'package'
            pack(archive, manifest, root)
            digest = file_hash(archive)
            archive.replace(self.blob(digest))
        return self._register(manifest, digest, compatible)

    def retain(self, manifest, source, digest):
        """Retain a verified producer archive without repacking or sharing writable inodes."""
        if not SHA256.fullmatch(digest):
            raise ValueError('invalid package digest')
        destination = self.blob(digest)
        if not destination.is_file() or file_hash(destination) != digest:
            destination.parent.mkdir(parents=True, exist_ok=True)
            with tempfile.TemporaryDirectory(dir=destination.parent) as temporary:
                pending = Path(temporary) / 'package'
                shutil.copyfile(source, pending)
                if file_hash(pending) != digest:
                    raise ValueError('archive changed during publication: ' + str(source))
                pending.replace(destination)
        return self._register(manifest, digest, compatible=True)

    def _register(self, manifest, digest, compatible):
        self._write_reference('build', manifest['build_key'], digest)
        self.index.remember(digest, manifest)
        if compatible:
            # Give new workspaces a stable default even when an exact rebuild
            # publishes a different artifact for the same compatible inputs.
            identity = manifest['selection_key']
            selection = self.directory / 'selection'
            selection.mkdir(exist_ok=True)
            with (selection / '.lock').open('a') as lock:
                fcntl.flock(lock, fcntl.LOCK_EX)
                try:
                    current = self.lookup('selection', identity)
                    if current and file_hash(current[1]) == current[0]:
                        return digest
                except (OSError, ValueError):
                    # A dangling or corrupt selection can be repopulated.
                    pass
                self._write_reference('selection', identity, digest)
        return digest

    def _write_reference(self, kind, identity, digest):
        reference = self.ref(kind, identity)
        reference.parent.mkdir(parents=True, exist_ok=True)
        with tempfile.NamedTemporaryFile(mode='w', dir=reference.parent,
                                         delete=False) as output:
            output.write(digest + '\n')
        Path(output.name).replace(reference)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest='command', required=True)
    inspect = commands.add_parser('inspect', help='print the archive manifest')
    inspect.add_argument('archive', type=Path)
    if __name__ == '__main__':
        sys.modules['tpkg'] = sys.modules[__name__]
    import tpkg_workflow
    tpkg_workflow.add_commands(commands)
    args = parser.parse_args()
    if args.command != 'inspect':
        tpkg_workflow.run(args)
        return
    with subprocess.Popen(['zstd', '-qdc', '--', str(args.archive)],
                          stdout=subprocess.PIPE) as process:
        try:
            with tarfile.open(fileobj=process.stdout, mode='r|') as archive:
                manifest = read_manifest(archive)
                payload_entries(manifest)
            # Inspect prints metadata; consume the stream to detect a broken
            # compressed archive without requiring a temporary output file.
            while process.stdout.read(1024 * 1024):
                pass
            if process.wait():
                raise ValueError('zstd package decompression failed')
        except BaseException:
            process.kill()
            raise
    print(json.dumps(manifest, indent=2, sort_keys=True))


if __name__ == '__main__':
    try:
        main()
    except (OSError, ValueError, KeyError, TypeError, tarfile.TarError,
            subprocess.CalledProcessError) as error:
        raise SystemExit('tpkg: ' + str(error))
