#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Source-based native ports: prepare, cross-build, stage and assemble packages.

Recipes are trusted repository build instructions. Preparation never changes a
developer's source checkout. Native binaries are never configure/test runners
on the host: recipes name host tools or explicit guest-test orchestration.
"""
import argparse
from contextlib import ExitStack
from dataclasses import dataclass
import fcntl
import hashlib
import json
import os
from pathlib import Path
import re
import shlex
import shutil
import stat
import struct
import subprocess
import sys
import tarfile
import tempfile
import zipfile
from port_sources import fetch_file
import port_contracts
import port_inputs
import feedback
import port_notices
import port_optimization as optimization
import rust_products
import llvm_build
import tpkg
import tpkg_abi as abi
from port_resolver import Resolver

ROOT = Path(__file__).resolve().parents[1]


def host_tool_path(recipe):
    """Use the same host tool search for exact provenance and compilation."""
    path = os.environ.get('PATH', os.defpath)
    if recipe.get('build_system') == 'firefox' and os.environ.get('FIREFOX_HOST'):
        host = Path(os.environ['FIREFOX_HOST']).absolute()
        path = os.pathsep.join((str(host / 'bin'), str(host / 'usr/bin'), path))
    return path


def extract_zip(archive, destination):
    """Extract regular files and directories from a pinned release ZIP."""
    with zipfile.ZipFile(archive) as data:
        for member in data.infolist():
            path = Path(member.filename)
            kind = stat.S_IFMT(member.external_attr >> 16)
            if (not path.parts or path.is_absolute() or '..' in path.parts
                    or '\\' in member.filename
                    or kind not in (0, stat.S_IFDIR if member.is_dir() else stat.S_IFREG)):
                raise ValueError('unsupported ZIP member: ' + member.filename)
            target = destination / path
            if member.is_dir():
                target.mkdir(parents=True, exist_ok=True)
            else:
                target.parent.mkdir(parents=True, exist_ok=True)
                with data.open(member) as source, target.open('xb') as output:
                    shutil.copyfileobj(source, output)


def digest(path, *, skip=None):
    """Hash file contents, or a tree's names, modes, links and file contents."""
    result = hashlib.sha256()
    paths = sorted(path.rglob('*')) if path.is_dir() else [path]
    for item in paths:
        if item == skip or '.git' in item.relative_to(path if path.is_dir() else path.parent).parts:
            continue
        result.update(str(item.relative_to(path) if path.is_dir() else item.name).encode())
        result.update(str(stat.S_IMODE(item.lstat().st_mode)).encode())
        if item.is_symlink():
            result.update(b'L' + os.readlink(item).encode())
        elif item.is_file():
            result.update(b'F')
            with item.open('rb') as stream:
                for block in iter(lambda: stream.read(1024 * 1024), b''):
                    result.update(block)
        else:
            result.update(b'D')
    return result.hexdigest()


def atomic_json(path, value):
    path.parent.mkdir(parents=True, exist_ok=True)
    temporary = path.with_suffix('.tmp')
    temporary.write_text(json.dumps(value, indent=2, sort_keys=True) + '\n')
    temporary.replace(path)


def inventory(tree):
    """Return a portable install manifest; never follow directory symlinks."""
    result = {}
    inodes = {}
    for path in sorted(tree.rglob('*')):
        relative = str(path.relative_to(tree))
        info = path.lstat()
        entry = dict(mode=stat.S_IMODE(info.st_mode))
        if path.is_symlink():
            entry.update(kind='link', target=os.readlink(path))
        elif path.is_dir():
            entry.update(kind='directory')
        elif path.is_file():
            entry.update(kind='file', sha256=tpkg.file_hash(path))
            identity = (info.st_dev, info.st_ino)
            if identity in inodes:
                entry['hardlink'] = inodes[identity]
            else:
                inodes[identity] = relative
        else:
            raise ValueError('unsupported package file: ' + relative)
        result[relative] = entry
    return result


def merge(payload, destination, owners=None, owner='package', *, skip_info_index=False, exclude=(),
          expected_files=None):
    """Merge a package into host staging, refusing conflicting content or modes.

    Parent symlinks are never install destinations. Absolute target symlinks
    remain literal target paths; the host must not dereference them.
    """
    manifest = inventory(payload)
    if expected_files is not None and manifest != expected_files:
        raise ValueError('package payload changed before merge: ' + owner)
    owners = owners if owners is not None else {}
    for relative, entry in manifest.items():
        if relative in exclude:
            continue
        source, target = payload / relative, destination / relative
        if skip_info_index and relative == 'usr/share/info/dir':
            if entry['kind'] != 'file':
                raise ValueError('package Info index must be a regular file')
            continue  # Aggregate metadata is regenerated after all packages merge.
        for parent in target.parents:
            if parent == destination:
                break
            if parent.is_symlink():
                raise ValueError('package parent is a symlink: ' + relative)
        exists = os.path.lexists(target)
        if exists:
            actual = inventory_one(target)
            expected = {k: v for k, v in entry.items() if k != 'hardlink'}
            if actual != expected:
                raise ValueError('package collision: /' + relative)
        else:
            target.parent.mkdir(parents=True, exist_ok=True)
            if entry['kind'] == 'directory':
                target.mkdir()
                target.chmod(entry['mode'])
            elif entry['kind'] == 'link':
                target.symlink_to(entry['target'])
            elif 'hardlink' in entry:
                os.link(destination / entry['hardlink'], target)
            else:
                shutil.copyfile(source, target)
                target.chmod(entry['mode'])
        owners.setdefault(relative, []).append(owner)
    return owners


def generate_info_index(tree, owners):
    """Build one shared Info menu from installed manuals, never package menus.

    install-info is a host data tool. Only primary regular manuals are inputs;
    split continuations and target symlinks must not become host file reads.
    """
    directory = tree / 'usr/share/info'
    for path in (tree / 'usr', tree / 'usr/share', directory):
        if path.is_symlink():
            raise ValueError('Info index parent must not be a symlink: ' + str(path))
    if not directory.is_dir():
        return
    manuals = sorted(path for path in directory.iterdir()
                     if not path.is_symlink() and path.is_file()
                     and re.fullmatch(r'.+\.info(?:\.(?:gz|bz2|xz))?', path.name))
    if not manuals:
        return
    tool = shutil.which('install-info')
    if not tool:
        raise ValueError('missing build-host tool: install-info (required for Info indexes)')
    index = directory / 'dir'
    if os.path.lexists(index):
        raise ValueError('Info index must be generated into a fresh assembly')
    for manual in manuals:
        subprocess.run([tool, '--dir-file=' + str(index), str(manual)], check=True,
                       env=dict(os.environ, LC_ALL='C', LANGUAGE='C', TZ='UTC'), umask=0o022)
    if index.exists():
        index.chmod(0o644)
        owners['usr/share/info/dir'] = ['@generated:install-info']


def inventory_one(path):
    info = path.lstat()
    item = dict(mode=stat.S_IMODE(info.st_mode))
    if path.is_symlink():
        return dict(item, kind='link', target=os.readlink(path))
    if path.is_dir():
        return dict(item, kind='directory')
    if path.is_file():
        return dict(item, kind='file', sha256=tpkg.file_hash(path))
    raise ValueError('unsupported existing file: ' + str(path))


def audit_payload(payload, *, efi_modules=False):
    """Validate native ELFs and report whether the package embeds the SDK runtime."""
    static_runtime = False
    for path in sorted(payload.rglob('*')):
        if path.is_symlink() or not path.is_file():
            continue
        with path.open('rb') as stream:
            if stream.read(4) != b'\x7fELF':
                continue
            stream.seek(0)
            header = stream.read(64)
        relative = path.relative_to(payload)
        if len(header) == 64 and header[16:18] == b'\x01\x00':
            # A development object is link input. It must never be installed as
            # an executable or admitted by the runtime ELF policy.
            firmware = (efi_modules and relative.parent == Path('usr/lib/grub/x86_64-efi')
                        and (relative.suffix == '.mod' or relative.name == 'kernel.img'))
            development = relative.parts[:2] == ('usr', 'lib') and relative.suffix == '.o'
            shoff, = struct.unpack_from('<Q', header, 40)
            ehsize, _, phnum, shentsize, shnum, shstr = struct.unpack_from('<6H', header, 52)
            if (header[4:7] != b'\x02\x01\x01' or header[18:20] != b'\x3e\x00'
                    or not (development or firmware)
                    or path.stat().st_mode & 0o111 or ehsize != 64 or phnum or shentsize != 64
                    or not shnum or shstr >= shnum or shoff < 64
                    or shoff + 64 * shnum > path.stat().st_size):
                raise ValueError('invalid native development object: ' + str(path))
            # The SDK actually ships the Tunix startup object. Other ET_REL
            # inputs (including Qt's generated resource objects) have not
            # been linked to libc. Their consumers already track them by
            # content, just like members of a static archive.
            static_runtime |= relative == Path('usr/lib/crt1.o')
            continue
        report = subprocess.check_output(['readelf', '-hlndWr', str(path)], text=True)
        if 'DYN ' not in report or 'SHSTK' not in report:
            raise ValueError('package ELF must be native PIE/shared with SHSTK: ' + str(path))
        if any(marker in report for marker in ('libc.so.6', 'ld-linux', '(RPATH)', '(TEXTREL)', 'R_X86_64_COPY')):
            raise ValueError('host or unsupported ELF ABI in package: ' + str(path))
        paths = abi.private_paths(report, relative)
        if paths and (path.stat().st_mode & 0o6000 or relative.parts[:3] == ('usr', 'libexec', 'drivers')):
            raise ValueError('privileged image with private RUNPATH: ' + str(path))
        if '(SYMBOLIC)' in report or re.search(r'\(FLAGS\).*\bSYMBOLIC\b', report):
            raise ValueError('unsupported symbolic-binding policy in package: ' + str(path))
        if 'INTERP' in report and '/lib/ld-tunix.so' not in report:
            raise ValueError('foreign interpreter in package: ' + str(path))
        if any('/' in name for name in re.findall(r'\(NEEDED\).*?\[([^]]+)\]', report)):
            raise ValueError('package dependency needs a basename SONAME, not a build path: ' + str(path))
        entry = re.search(r'Entry point address:\s*(0x[0-9a-fA-F]+)', report)
        if 'INTERP' not in report and entry and int(entry[1], 16):
            static_runtime = True
    return static_runtime



def split_output(payload, destination, spec):
    """Move development payloads or extract debug symbols from fresh build files."""
    def create_parent(target):
        target.parent.mkdir(parents=True, exist_ok=True)
        for parent in target.parents:
            if parent == destination:
                break
            parent.chmod(0o755)

    paths = list(spec.get('paths', []))
    for pattern in spec.get('globs', []):
        relative = Path(pattern)
        if relative.is_absolute() or '..' in relative.parts or '**' in pattern:
            raise ValueError('invalid split package glob: ' + pattern)
        matches = sorted(str(path.relative_to(payload)) for path in payload.glob(pattern))
        if not matches:
            raise ValueError('split package glob did not match: ' + pattern)
        paths.extend(matches)
    for name in dict.fromkeys(paths):
        relative = Path(name)
        if relative.is_absolute() or '..' in relative.parts or relative == Path('.'):
            raise ValueError('invalid split package path: ' + name)
        source = payload / relative
        if not source.parent.resolve().is_relative_to(payload.resolve()):
            raise ValueError('split package path traverses outside its payload: ' + name)
        target = destination / relative
        create_parent(target)
        source.rename(target)
        # Prune empty directories before recording the base package.
        for parent in source.parents:
            if parent == payload or next(parent.iterdir(), None):
                break
            parent.rmdir()
    for name in spec.get('debug', []):
        relative = Path(name)
        source = payload / relative
        if (relative.is_absolute() or '..' in relative.parts or source.is_symlink() or
                not source.resolve().is_relative_to(payload.resolve()) or not source.is_file()):
            raise ValueError('invalid split debug input: ' + name)
        if '.debug_info' not in subprocess.check_output(['readelf', '-WS', source], text=True):
            raise ValueError('no DWARF to package: ' + name)
        target = destination / 'usr/lib/debug' / relative.with_suffix(relative.suffix + '.debug')
        create_parent(target)
        subprocess.run(['objcopy', '--only-keep-debug', source, target], check=True)
        target.chmod(0o644)
        subprocess.run(['objcopy', '--strip-debug', '--add-gnu-debuglink=' + str(target), source], check=True)


@dataclass
class Source:
    """One prepared-tree key, with read-only lookup pins for older packages."""
    spec: dict
    key: str
    patches: list
    legacy_keys: tuple


@dataclass
class Request:
    """Source and policy inputs shared by all compatible binary selections."""
    name: str
    recipe: dict
    directory: Path
    source: Source
    selection: dict
    roots: list
    supplements: tuple
    previous_selection: dict | None = None

    @property
    def generator_cache(self):
        # Host generators only see the pinned release and scanner patch.
        # A notice on the Python orchestrator does not change their binaries.
        return self.previous_selection or self.selection


@dataclass
class Build:
    """Provenance of an exact source build in its private dependency view."""
    key: str
    selection_key: str
    payloads: dict
    host_tools: dict
    tool_inputs: dict


class Ports:
    """One serialized build workspace; independent Make builds use distinct roots."""
    def __init__(self, build, sdk=None, recipes=None, cache=None, features=()):
        self.build = Path(build).resolve()
        self.sdk = Path(sdk).resolve() if sdk else self.build / 'sdk'
        self.recipes = Path(recipes).resolve() if recipes else ROOT / 'ports'
        self.cache = tpkg.Cache(cache) if cache is not None else None
        self.work = self.build / 'ports'
        self.profiles = feedback.Store(self.cache, self.build, os.environ.get('TPKG_PGO', 'auto'),
                                       os.environ.get('TPKG_PROFILE_DIR'))
        self.work.mkdir(parents=True, exist_ok=True)
        self._names = None
        self._providers = None
        self.features = {}
        for value in features:
            match = re.fullmatch(r'([a-z0-9][a-z0-9+_.-]*)\.([a-z0-9_-]+)=(on|off)', value)
            if not match:
                raise ValueError('expected PORT.FEATURE=on or PORT.FEATURE=off')
            port, feature, state = match.groups()
            if (port, feature) in self.features:
                raise ValueError('duplicate port feature: ' + value)
            self.features[port, feature] = state == 'on'
        for port, feature in self.features:
            if feature not in self.recipe(port)[0].get('features', {}):
                raise ValueError(f'unknown port feature: {port}.{feature}')

    def source_recipe(self, path):
        value = json.loads(path.read_text())
        if value.get('version') != 1 or value.get('name') != path.parent.name:
            raise ValueError('unsupported/mismatched recipe: ' + str(path))
        if self.recipes == ROOT / 'ports' and 'package_version' not in value:
            raise ValueError('missing package_version: ' + str(path))
        packaging = path.with_name('package-outputs.json')
        if packaging.is_file():
            outputs = json.loads(packaging.read_text())
            if value.get('build_system') != 'native-product' or outputs.keys() - {
                'package_revision', 'package_name', 'abi_revision', 'subpackages', 'provides', 'replaces'
            }:
                raise ValueError('invalid native product packaging: ' + str(packaging))
            value.update(outputs)
        tpkg.identity(value)
        optimization.policy(value, {'flags': []})
        return value

    def output_specs(self, recipe):
        for name, spec in recipe.get('subpackages', {}).items():
            if name in ('dev', 'dbg'):
                name = recipe['name'] + '-' + name
            if not tpkg.TOKEN.fullmatch(name) or (self.recipes / name / 'package.json').exists():
                raise ValueError('invalid or colliding package output: ' + name)
            yield name, spec

    def recipe_index(self):
        """Index binary aliases and split outputs once per workflow."""
        index = {}
        if self.recipes == rust_products.RECIPE.parent:
            for recipe in rust_products.recipes():
                index[recipe['name']] = (recipe, rust_products.RECIPE)
        for path in sorted(self.recipes.glob('*/package.json')):
            parent = self.source_recipe(path)
            abi.revision(parent)
            primary = parent.get('package_name', parent['name'])
            aliases = {parent['name']: parent, primary: parent}
            for output, spec in self.output_specs(parent):
                abi.revision(spec)
                runtime = spec.get('runtime_dependencies', [primary] if spec.get('debug') else [])
                if output in aliases:
                    raise ValueError('duplicate binary package: ' + output)
                aliases[output] = dict(tpkg.identity(dict(parent, name=output)), version=1,
                                       output=primary, runtime_dependencies=runtime,
                                       provides=spec.get('provides', []))
            for alias, recipe in aliases.items():
                if not tpkg.TOKEN.fullmatch(alias) or alias in index:
                    raise ValueError('invalid or duplicate binary package: ' + alias)
                index[alias] = (recipe, path.parent)
        return index

    def recipe(self, name):
        if not tpkg.TOKEN.fullmatch(name):
            raise ValueError('invalid port name: ' + name)
        if self._names is None:
            path = self.recipes / name / 'package.json'
            if path.is_file():
                return self.source_recipe(path), path.parent
            index = self.recipe_index()
        else:
            index = self._names
        if name not in index:
            raise ValueError('unknown port or package: ' + name)
        recipe, directory = index[name]
        return dict(recipe), directory

    def binary_name(self, name):
        recipe, _ = self.recipe(name)
        return recipe.get('package_name', recipe['name'])

    def training_source(self, name):
        """A profile always belongs to the producer of the complete split group."""
        recipe, _ = self.recipe(name)
        if 'output' in recipe:
            recipe, _ = self.recipe(recipe['output'])
        if 'pgo' not in recipe.get('optimization', {}):
            raise ValueError('no training workload declared for ' + name)
        return recipe.get('package_name', recipe['name'])

    def report_optimization(self, sdk, names):
        """Describe the effective policy without building or opening any raw profiles."""
        seen = set()
        for name in names or sorted(self._names):
            recipe, _ = self.recipe(name)
            if 'output' in recipe:
                recipe, _ = self.recipe(recipe['output'])
            source = recipe['name']
            if source in seen:
                continue
            seen.add(source)
            info = optimization.policy(recipe, sdk['profile'])
            if training := recipe.get('optimization', {}).get('pgo'):
                request = self.request(source, sdk)
                info.update(request.selection.get('optimization', {}))
                pin = info.pop('pgo', None)
                disabled = (not self.profiles.enabled or info['lto'] != 'full' or
                            info.get('compiler') == 'clang')
                state = 'disabled' if disabled else 'untrained'
                if pin:
                    state = 'candidate' if request.name in self.profiles.trials else 'active'
                    info['profile_digest'] = pin['digest']
                info['pgo'] = dict(**training, state=state)
            print(json.dumps(dict(port=source, **info), sort_keys=True))

    def names(self):
        yield from sorted(self.recipe_index())

    def plan(self, names, runtime_only=False):
        result, visiting, complete = [], set(), set()
        def visit(name):
            name = self.binary_name(name)
            if name in visiting:
                raise ValueError('port dependency cycle: ' + name)
            if name in complete:
                return
            recipe, _ = self.recipe(name)
            visiting.add(name)
            dependencies = self.runtime_dependencies(recipe)
            if not runtime_only:
                # A source build publishes all siblings together. The source's
                # own runtime outputs do not belong in its input sysroot.
                siblings = {output for output, _ in self.output_specs(recipe)}
                dependencies = [dependency for dependency in dependencies if dependency not in siblings]
                dependencies += self.checked_dependencies(recipe, 'build_dependencies')
                if 'output' in recipe:
                    dependencies.insert(0, recipe['output'])
            for dependency in dependencies:
                visit(dependency)
            visiting.remove(name)
            complete.add(name)
            result.append(name)
        roots = names if runtime_only else self.plan(names, runtime_only=True)
        for name in roots:
            visit(name)
        return result

    def checked_dependencies(self, recipe, kind):
        if self._providers is None:
            recipes = self._names or self.recipe_index()
            providers = tpkg.providers({name: value for name, (value, _) in recipes.items()
                                        if name == value.get('package_name', name)})
            # Source aliases refer to the binary's actual version, even when
            # it also declares an unversioned compatibility Provides.
            for name, (value, _) in recipes.items():
                binary = value.get('package_name', name)
                if name != binary:
                    providers[name] = [(binary, value)]
            if self._names is not None:
                self._providers = providers
        else:
            providers = self._providers
        return list(dict.fromkeys(tpkg.resolve(recipe['name'], text, providers)
                                  for text in tpkg.relations(recipe, kind)))

    def runtime_dependencies(self, recipe):
        return self.checked_dependencies(recipe, 'runtime_dependencies')

    def runtime_relations(self, recipe):
        """Keep all alternatives for native installs, including absent ports."""
        names = self._names or self.recipe_index()
        result = []
        for text in tpkg.relations(recipe, 'runtime_dependencies'):
            branches = []
            for name, bounds in tpkg.alternatives(text):
                binary = self.binary_name(name) if name in names else name
                branches.append(binary + bounds)
            result.append('|'.join(branches))
        return list(dict.fromkeys(result))

    def source_spec(self, recipe, directory):
        """Resolve source pins into self-contained package provenance."""
        source = recipe['source']
        if 'metadata' in source:
            # Bash's existing source manifest remains the authority for release
            # and upstream patch hashes; recipes need not duplicate those pins.
            metadata = json.loads((directory / source['metadata']).read_text())
            source = dict(kind='archive', url=metadata['archive'], sha256=metadata['sha256'],
                          upstream_patches=[dict(url=metadata['patch_base'] + p['name'],
                                                 sha256=p['sha256'], strip=0)
                                            for p in metadata.get('patches', [])])
        if source['kind'] == 'submodule' and 'commit' not in source:
            entry = subprocess.check_output(['git', '-C', str(ROOT), 'ls-files', '--stage', '--', source['path']], text=True)
            fields = entry.split()
            if len(fields) != 4 or fields[0] != '160000' or fields[2] != '0':
                raise ValueError('source is not a resolved submodule gitlink: ' + source['path'])
            source = dict(source, commit=fields[1])
        if any('repo_path' in entry for entry in source.get('files', [])):
            if source['kind'] != 'local':
                raise ValueError('repository source files require a local port')
            files = []
            for entry in source['files']:
                if 'repo_path' in entry:
                    repo_file = (ROOT / entry['repo_path']).resolve()
                    if not repo_file.is_relative_to(ROOT) or not repo_file.is_file():
                        raise ValueError('invalid supplemental repository file: ' + entry['repo_path'])
                    entry = dict(entry, sha256=tpkg.file_hash(repo_file))
                files.append(entry)
            source = dict(source, files=files)
        return source

    def source_inputs(self, recipe, directory):
        source = self.source_spec(recipe, directory)
        kind = source['kind']
        legacy = []
        fingerprint = hashlib.sha256(b'prepared-source-v1\0' + json.dumps(source, sort_keys=True).encode())
        series = directory / 'patches/series'
        patches = []
        if series.exists():
            for line in series.read_text().splitlines():
                if not line.strip() or line.lstrip().startswith('#'):
                    continue
                patch = directory / 'patches' / line.strip()
                if patch.parent != directory / 'patches' or not patch.is_file():
                    raise ValueError('invalid patch series entry: ' + line)
                patches.append(patch)
                fingerprint.update(patch.name.encode() + patch.read_bytes())
        if kind in ('local', 'submodule'):
            original = (ROOT / source['path']).resolve()
            if not original.is_relative_to(ROOT) or not original.is_dir():
                raise ValueError('invalid source checkout: ' + str(original))
            if kind == 'submodule':
                revision = subprocess.check_output(['git', '-C', str(original), 'rev-parse', 'HEAD'], text=True).strip()
                if revision != source['commit']:
                    raise ValueError('submodule revision differs from recipe: ' + recipe['name'])
                fingerprint.update(revision.encode())
            pins = port_inputs.checkout_pins(original)
            for pin in pins[1:]:
                previous = fingerprint.copy()
                previous.update(pin.encode())
                legacy.append(previous.hexdigest())
            fingerprint.update(pins[0].encode())
        elif kind == 'rust-product':
            fingerprint.update(tpkg.json_bytes(rust_products.producer_inputs(recipe['name'])))
        elif kind == 'gcc-product':
            previous = fingerprint.copy()
            # All split packages come from the same compiler configuration.
            for path in ('toolchain/patches/gcc-15.2.0.patch', 'tools/toolchain_products.py',
                         'tools/toolchain_source.py', 'mk/gnu-cross.mk'):
                data = (ROOT / path).read_bytes()
                fingerprint.update(data)
                previous.update(port_inputs.before_notice(data))
            legacy.append(previous.hexdigest())
        elif kind == 'archive':
            checksum = source['sha256']
            if not re.fullmatch('[0-9a-f]{64}', checksum):
                raise ValueError('invalid archive checksum')
        else:
            raise ValueError('unsupported source kind: ' + kind)
        return Source(source, fingerprint.hexdigest(), patches, tuple(legacy))

    def prepare(self, name, inputs=None):
        if inputs is None:
            inputs = self.source_inputs(*self.recipe(name))
        source, key, patches = inputs.spec, inputs.key, inputs.patches
        kind = source['kind']
        if kind == 'rust-product':
            checksum, path = rust_products.saved(self.recipe(name)[0])
            if not path.is_file() or tpkg.file_hash(path) != checksum:
                raise ValueError('missing or corrupt Rust product; run make rust-packages')
            return path, key
        if kind == 'gcc-product':
            products = Path(os.environ.get('GNU_PRODUCTS', self.build / 'gnu-cross/products'))
            product = products.resolve() / name
            if not product.is_dir():
                raise ValueError('build the native compiler package inputs with make gnu-seed')
            return product, key
        if kind in ('local', 'submodule'):
            original = (ROOT / source['path']).resolve()
        else:
            checksum = source['sha256']
            archive = self.build / 'distfiles' / (checksum + '.tar')
            fetch_file(source['url'], archive, checksum)
        destination = self.work / 'sources' / (name + '-' + key[:20])
        record = destination.with_name(destination.name + '.json')
        if destination.exists():
            if not record.exists() or json.loads(record.read_text()).get('tree_sha256') != digest(destination):
                raise ValueError('prepared source was modified; preserve/move it and update the patch series: ' + str(destination))
        if not destination.exists():
            destination.parent.mkdir(exist_ok=True)
            with tempfile.TemporaryDirectory(dir=destination.parent) as temporary:
                temporary = Path(temporary)
                tree = temporary / 'source'
                if kind == 'archive':
                    unpack = temporary / 'unpack'
                    unpack.mkdir()
                    # GNU ed distributes lzip-compressed tar files. Decode with
                    # an explicit host tool, then apply the same safe tar filter
                    # as every other archive; never run target extraction tools.
                    decoded = archive
                    with archive.open('rb') as stream:
                        lzip = stream.read(4) == b'LZIP'
                    if lzip:
                        tool = shutil.which('lzip')
                        if not tool:
                            raise ValueError('missing build-host tool: lzip')
                        decoded = temporary / 'decoded.tar'
                        with decoded.open('wb') as output:
                            subprocess.run([tool, '-dc', str(archive)], stdout=output, check=True)
                    if zipfile.is_zipfile(decoded):
                        extract_zip(decoded, unpack)
                    else:
                        with tarfile.open(decoded) as data:
                            data.extractall(unpack, filter='data')
                    members = list(unpack.iterdir())
                    original = members[0] if len(members) == 1 and members[0].is_dir() else unpack
                shutil.copytree(original, tree, symlinks=True, ignore=shutil.ignore_patterns('.git'))
                for entry in source.get('upstream_patches', []):
                    patch = self.build / 'distfiles' / (entry['sha256'] + '.patch')
                    fetch_file(entry['url'], patch, entry['sha256'])
                    subprocess.run(['patch', '--batch', '--forward', '--fuzz=0',
                                    '-p' + str(entry.get('strip', 1)), '-i', str(patch)], cwd=tree, check=True)
                for entry in source.get('files', []):
                    relative = Path(entry['path'])
                    checksum = entry['sha256']
                    if (not relative.parts or relative.is_absolute() or '..' in relative.parts
                            or not re.fullmatch('[0-9a-f]{64}', checksum)):
                        raise ValueError('invalid supplemental source')
                    target = tree / relative
                    if target.exists() or target.is_symlink() or target.resolve() != target:
                        raise ValueError('invalid supplemental source destination: ' + str(relative))
                    if 'repo_path' in entry:
                        target.parent.mkdir(parents=True, exist_ok=True)
                        shutil.copyfile((ROOT / entry['repo_path']).resolve(), target)
                        if tpkg.file_hash(target) != checksum:
                            raise ValueError('supplemental repository file changed during preparation: ' + str(relative))
                    else:
                        if not target.parent.is_dir():
                            raise ValueError('missing supplemental source directory: ' + str(relative))
                        cached = self.build / 'distfiles' / (checksum + '.data')
                        fetch_file(entry['url'], cached, checksum)
                        shutil.copyfile(cached, target)
                for patch in patches:
                    subprocess.run(['patch', '--batch', '--forward', '--fuzz=0', '-p1', '-i', str(patch)],
                                   cwd=tree, check=True)
                tree_hash = digest(tree)
                tree.rename(destination)
                atomic_json(record, dict(source_key=key, tree_sha256=tree_hash))
        return destination, key

    def environment(self, recipe, directory, sdk):
        metadata = json.loads((sdk / 'sdk.json').read_text())
        prefix = metadata['target'] + '-'
        environment = os.environ.copy()
        # Only host-executable SDK tools enter PATH, never sysroot/usr/bin.
        # Bare tool names also avoid embedding a possibly spaced SDK directory
        # into upstream Make/compiler command variables.
        host_path = host_tool_path(recipe)
        environment['PATH'] = str(sdk / 'bin') + os.pathsep + host_path
        for key in ('MAKEOVERRIDES', 'CPATH', 'C_INCLUDE_PATH', 'CPLUS_INCLUDE_PATH', 'LIBRARY_PATH',
                    'CFLAGS', 'CXXFLAGS', 'CPPFLAGS', 'LDFLAGS', 'LIBS', 'CONFIG_SITE', 'PKG_CONFIG_PATH'):
            environment.pop(key, None)
        # Inherit jobserver descriptors but do not leak Tunix's command-line
        # Make variables into unrelated upstream projects.
        # Scrub inherited assignments below, then let each upstream Make pass
        # its own recipe arguments (DESTDIR, reduced SUBDIRS, etc.) to children.
        # An empty MAKEOVERRIDES would also discard those new assignments.
        environment.pop('MAKEOVERRIDES', None)
        inherited = shlex.split(environment.get('MAKEFLAGS', ''))
        if '--' in inherited:
            inherited = inherited[:inherited.index('--')]
        environment['MAKEFLAGS'] = shlex.join(a for a in inherited if '=' not in a or a.startswith('--jobserver-auth='))
        host_cc = os.environ.get('HOST_CC', 'gcc')
        host_command = host_cc + ' ' + shlex.join(recipe.get('host_cflags', []))
        environment.update(CC=prefix + 'gcc', LD=prefix + 'ld', AR=prefix + 'ar', RANLIB=prefix + 'ranlib',
                           NM=prefix + 'nm', STRIP=prefix + 'strip', PKG_CONFIG=prefix + 'pkg-config',
                           CC_FOR_BUILD=host_command.strip(), HOSTCC=host_command.strip(),
                           LC_ALL='C', TZ='UTC', PYTHONDONTWRITEBYTECODE='1', CONFIG_SITE=str(directory / 'config.site') if
                           (directory / 'config.site').exists() else '/dev/null',
                           SOURCE_DATE_EPOCH=str(recipe.get('source_date_epoch', 0)))
        environment['TUNIX_SYSROOT'] = str(sdk / 'sysroot')
        environment['CFLAGS'] = shlex.join(recipe.get('cflags', []))
        environment['LDFLAGS'] = shlex.join(recipe.get('ldflags', []))
        for tool in recipe.get('host_tools', ['make']):
            if not shutil.which(tool, path=host_path):
                raise ValueError('missing build-host tool: ' + tool)
        return environment

    def sdk_inputs(self):
        metadata = json.loads((self.sdk / 'sdk.json').read_text())
        # SDK export and the port workflow hold the existing SDK lock. Record
        # one exact snapshot per command, even when building a whole closure.
        runtime = [self.sdk / 'sysroot/usr/lib' / name for name in ('libc.a', 'crt1.o')]
        headers = inventory(self.sdk / 'sysroot/usr/include')
        return {
            'exact': digest(self.sdk),
            'headers': {'usr/include/' + path: entry for path, entry in headers.items()},
            'target': metadata.get('tpkg_target'),
            'tools': {name: metadata[name] for name in ('cc', 'ld', 'ar', 'ranlib', 'nm', 'strip', 'readelf')
                      if name in metadata},
            'profile': dict(target=metadata['target'], flags=metadata.get('flags', []),
                            compiler=metadata.get('compiler_version'),
                            binutils=metadata.get('tool_versions', {})),
            'static_runtime': tpkg.key([tpkg.file_hash(path) for path in runtime if path.is_file()]),
        }

    def publish_package(self, stage, manifest):
        name = manifest['name']
        package = self.build / 'packages' / name
        if self.cache:
            artifact = self.cache.publish(manifest, stage / 'root', bool(manifest['target']))
            atomic_json(stage / 'artifact.json', dict(sha256=artifact, manifest=tpkg.key(manifest)))
            print('Published tpkg: ' + str(self.cache.blob(artifact)))
        atomic_json(stage / 'manifest.json', manifest)
        if package.exists():
            shutil.rmtree(package)
        stage.rename(package)
        print('Packaged native port: ' + name)

    def restore_package(self, name, reference, matches):
        checksum, archive = reference
        if tpkg.file_hash(archive) != checksum:
            raise ValueError('artifact digest mismatch')
        package = self.build / 'packages' / name
        package.parent.mkdir(parents=True, exist_ok=True)
        with tempfile.TemporaryDirectory(prefix=name + '-', dir=package.parent) as temp:
            stage = Path(temp) / 'package'
            stage.mkdir()
            restored = tpkg.unpack(archive, stage, matches, inventory)
            atomic_json(stage / 'manifest.json', restored)
            atomic_json(stage / 'artifact.json', dict(sha256=checksum, manifest=tpkg.key(restored)))
            if package.exists():
                package.rename(Path(temp) / 'previous')
            stage.rename(package)
        return archive

    def publish_outputs(self, stage, manifest, recipe, dependencies, contracts, opened, notice):
        # Keep all outputs available until we have bound imports between
        # siblings. A failed contract check cannot publish a partial group.
        payload = stage / 'root'
        outputs = sorted(self.output_specs(recipe))
        records = {manifest['name']: manifest}
        stages = {manifest['name']: stage}
        revisions = {manifest['name']: abi.revision(recipe)}
        with ExitStack() as work:
            for name, spec in sorted(outputs, key=lambda output: not output[1].get('debug')):
                temporary = work.enter_context(tempfile.TemporaryDirectory(prefix=name + '-', dir=payload.parent))
                stages[name] = Path(temporary)
                root = stages[name] / 'root'
                root.mkdir()
                split_output(payload, root, spec)
                if not any(root.iterdir()):
                    raise ValueError('empty package output: ' + name)
                port_notices.install(root, name, notice)
                files = inventory(root)
                key = tpkg.key(dict(parent=manifest['build_key'], output=name, files=files))
                manifest.setdefault('outputs', {})[name] = key
                output = dict(manifest, name=name, build_key=key, selection_key=key, files=files,
                              build_dependencies=[manifest['name']],
                              dependency_payloads={}, runtime_dependencies=self.runtime_relations(spec))
                for field in ('capability_profiles', 'config_files', 'provides', 'conflicts',
                              'breaks', 'replaces', 'replaces_files', 'outputs'):
                    output.pop(field, None)
                    if field in spec:
                        output[field] = spec[field]
                if spec.get('debug'):
                    executables = {path: tpkg.file_hash(payload / path) for path in spec['debug']}
                    debug_abi = manifest['name'] + '-symbols-' + tpkg.key(executables)
                    manifest.setdefault('provides', []).append(debug_abi)
                    output['runtime_dependencies'] = [debug_abi]
                records[name] = output
                revisions[name] = abi.revision(spec) if 'abi_revision' in spec else abi.revision(recipe)
            port_notices.install(payload, manifest['name'], notice)
            manifest['files'] = inventory(payload)
            images = {name: abi.scan(stages[name] / 'root', record['files'])
                      for name, record in records.items()}
            interfaces = port_contracts.describe(records, images, contracts, revisions,
                                                 self.resolver.contracts.runtime)
            for name, record in records.items():
                record['interfaces'] = interfaces[name]
                closure = self.plan([name], runtime_only=True)
                undeclared = interfaces[name]['dependencies'].keys() - set(closure)
                if undeclared:
                    raise ValueError(f'{name}: undeclared runtime provider {min(undeclared)}')
            # On notification failure any input visible in this sysroot
            # could have been used. A copied compiler/guest product has no
            # local build steps unless it also declares install commands.
            copy_only = port_contracts.packaged_product(manifest) and not recipe.get('install_commands')
            declared = set() if copy_only else {entry['name'] for entry in dependencies}
            manifest['build_inputs'] = port_inputs.capture(dependencies, opened, declared)
            for dependency, inputs in manifest['build_inputs'].items():
                inputs['source_tree'] = self.resolver.source_tree(dependency)
                inputs['revision'] = contracts[dependency]['revision']
            for name in manifest.get('outputs', {}):
                self.publish_package(stages[name], records[name])
            self.publish_package(stage, manifest)

    def native_product(self, name, directory, selection, source_spec):
        expected = dict(recipe=digest(directory, skip=directory / 'package-outputs.json'),
                        source=source_spec['sha256'],
                        script=selection['native_recipe'], extraction=selection['native_extractor'])
        workspaces = [(self.build, self.sdk)]
        if shared := os.environ.get('GNU_NATIVE_BUILD'):
            workspace = Path(shared).resolve()
            workspaces.append((workspace, workspace / 'sdk'))
        current = json.loads((self.sdk / 'sdk.json').read_bytes())
        def comparable(metadata):
            result = {key: value for key, value in metadata.items() if key not in ('ar', 'ranlib')}
            result['flags'] = [flag for flag in metadata['flags'] if
                               flag not in ('-flto', '-fno-lto', '-fno-fat-lto-objects')]
            return result
        for workspace, sdk in workspaces:
            source = workspace / 'native-products' / name
            receipt = source.with_suffix('.json')
            if not source.is_dir() or not receipt.is_file() or not (sdk / 'sdk.json').is_file():
                continue
            metadata = (sdk / 'sdk.json').read_bytes()
            provenance = json.loads(receipt.read_bytes())
            if (comparable(json.loads(metadata)) == comparable(current) and
                provenance['inputs'].get('sdk') == hashlib.sha256(metadata).hexdigest() and
                all(provenance['inputs'].get(key) == value for key, value in expected.items()) and
                provenance.get('tree') == digest(source)):
                return source, provenance
        raise ValueError('no matching native product; build the saved product with make gnu-' + name)

    def request(self, name, sdk, *, allow_feedback=True):
        recipe, directory = self.recipe(name)
        source_name = recipe['name']
        name = recipe.get('package_name', source_name)
        standalone_feature = recipe.pop('standalone_static_feature', None)
        enabled = {}
        for name_feature, options in sorted(recipe.get('features', {}).items()):
            default = options['default']
            if type(default) is not bool:
                raise ValueError('invalid feature default: ' + name_feature)
            enabled[name_feature] = self.features.get((source_name, name_feature), default)
            choice = options.get('on' if enabled[name_feature] else 'off', {})
            for field, arguments in choice.items():
                if (field not in ('configure_args', 'make_args', 'cflags') or
                        not isinstance(arguments, list) or
                        not all(isinstance(item, str) for item in arguments)):
                    raise ValueError('unsupported feature arguments: ' + name_feature)
                recipe[field] = recipe.get(field, []) + arguments
        if standalone_feature is not None and (not isinstance(standalone_feature, str) or
                                               standalone_feature not in enabled):
            raise ValueError('standalone_static_feature must name a port feature: ' + name)
        standalone = enabled.get(standalone_feature, False)
        inputs = self.source_inputs(recipe, directory)
        siblings = {output for output, _ in self.output_specs(recipe)}
        runtime = self.runtime_dependencies(recipe)
        roots = [dependency for dependency in runtime
                 if dependency not in siblings] + self.checked_dependencies(recipe, 'build_dependencies')
        # Exclude test orchestration from artifact identity. The runner still
        # picks up these changes on the next port-test invocation.
        build_recipe = {k: v for k, v in recipe.items() if k not in ('guest_test', 'test_dependencies')}
        # Training is independent of an ordinary build. Only a selected,
        # content-addressed profile changes the producer request.
        if 'optimization' in build_recipe:
            settings = dict(build_recipe.pop('optimization'))
            settings.pop('pgo', None)
            if settings:
                build_recipe['optimization'] = settings
        supplements = port_inputs.checkout_pins(directory, recipe=True)
        selection = dict(format=tpkg.FORMAT, source=inputs.key,
                         recipe=build_recipe, supplemental=supplements[0],
                         target=sdk['target'], profile=sdk['profile'])
        options = optimization.selection(recipe, sdk['profile'])
        if options:
            selection['optimization'] = options
        if recipe.get('build_system') == 'rust-product':
            selection['profile'] = rust_products.profile()
        if recipe.get('build_system') == 'cargo':
            # A binary hit needs the pinned target and patches, never the
            # host compiler itself. The exact build also records its slot.
            selection['rust'] = dict(release=rust_products.PINS['rust'],
                                     inputs=tpkg.key(rust_products.compiler_inputs()),
                                     builder=tpkg.file_hash(ROOT / 'tools/rust/cargo_port.py'),
                                     notices=tpkg.file_hash(ROOT / 'tools/rust/notices.py'))
        if recipe.get('build_system') == 'llvm':
            selection['llvm'] = dict(compiler=llvm_build.inputs(self),
                                     tools={f: tpkg.file_hash(ROOT / 'tools' / f) for f in (
                                         'llvm_build.py', 'llvm/native.sh', 'llvm/tunix.cmake',
                                         'llvm/install.py', 'rust/cmake/Platform/Tunix.cmake')})
        if recipe.get('build_system') == 'firefox':
            # A cache hit needs the recipe, never a bootstrapped compiler.
            if not enabled['clang'] or '-flto' not in sdk['profile']['flags']:
                if self.features.get((source_name, 'cfi')):
                    raise ValueError('Firefox virtual-call CFI requires Clang and an LTO SDK')
                enabled['cfi'] = False
            if enabled.get('clang'):
                selection['clang'] = llvm_build.inputs(self)
                target = optimization.policy(recipe, sdk['profile'])
                selection['optimization'] = dict(target, compiler='clang', cfi=enabled['cfi'],
                                                 lto='off' if target['lto'] == 'off' else 'thin')
            selection['firefox'] = dict(
                rust=tpkg.key(rust_products.compiler_inputs()),
                tools={name: tpkg.file_hash(ROOT / 'tools' / name) for name in (
                    'rust/libc.rs', 'rust/libc.h', 'firefox/build.py',
                    'firefox/crates.py', 'firefox/socket.rs', 'firefox/layout.py')})
        if recipe.get('subpackages'):
            selection['output_format'] = 2
        if recipe.get('qt_linguist') and (
                not recipe.get('qt_host_tools') or
                recipe.get('build_system') not in ('cmake', 'cmake-ninja')):
            raise ValueError('qt_linguist requires Qt host tools and CMake: ' + name)
        if recipe.get('qt_host_tools'):
            import qt_host
            selection['qt_generators'] = qt_host.specification(self.recipes, recipe['qt_host_tools'])
            if recipe.get('qt_linguist'):
                import qt_linguist
                tools, path = self.recipe('qt6-l10n-tools')
                selection['qt_linguist'] = qt_linguist.specification(
                    selection['qt_generators'], tools, self.source_inputs(tools, path))
        # A legacy dependency can now resolve to a different binary name.
        if runtime != tpkg.preferred_names(recipe, 'runtime_dependencies'):
            selection['runtime_packages'] = runtime
        if recipe.get('build_system') == 'native-product':
            # The release checksum alone does not identify native configure
            # choices or the build script executed by the target compiler.
            selection['native_extractor'] = tpkg.file_hash(ROOT / 'tools/native_package_extract.py')
            selection['native_recipe'] = tpkg.file_hash(ROOT / 'tests/toolchain' / ('native-' + name + '.sh'))
        if name == 'tunix-devel':
            selection['headers'] = digest(self.sdk / 'sysroot/usr/include')
            # This package ships the archives themselves. Keep their content
            # in its key even when the shared-library interface is unchanged.
            for soname in abi.CLIENT_LIBRARIES:
                archive = soname.split('.so.', 1)[0] + '.a'
                selection[archive] = tpkg.file_hash(self.sdk / 'sysroot/usr/lib' / archive)
        if enabled:
            selection['features'] = enabled
        if standalone:
            selection['standalone_static'] = True
        # These host helpers are pinned separately from the recipe directory.
        # Keep the exact request intact, even when a prior binary is reusable.
        if allow_feedback and 'clang' not in selection and '-flto' in sdk['profile']['flags']:
            pin = self.profiles.pin(name, recipe, selection)
            if pin:
                selection['optimization'] = dict(optimization.policy(recipe, sdk['profile']), pgo=pin)
        previous = dict(selection)

        def old_pin(path):
            return hashlib.sha256(port_inputs.before_notice(path.read_bytes())).hexdigest()

        if 'qt_generators' in selection:
            previous['qt_generators'] = dict(selection['qt_generators'],
                                               recipe=old_pin(ROOT / 'tools/qt_host.py'))
            if 'qt_linguist' in selection:
                previous['qt_linguist'] = dict(selection['qt_linguist'],
                    helper=old_pin(ROOT / 'tools/qt_linguist.py'), qt=previous['qt_generators'])
        if 'native_recipe' in selection:
            previous['native_recipe'] = old_pin(ROOT / 'tests/toolchain' / ('native-' + name + '.sh'))
            previous['native_extractor'] = old_pin(ROOT / 'tools/native_package_extract.py')
        return Request(name, recipe, directory, inputs, selection, roots, supplements,
                       previous if previous != selection else None)

    def exact_build(self, request, sdk, dependency_records):
        recipe = request.recipe
        dependencies = {record['name']: tpkg.key(record['files']) for record in dependency_records}
        if recipe.get('build_system') == 'rust-product':
            # The Rust producer consumes the declared target products. Host
            # tools used to manufacture those providers are not its inputs.
            dependencies = {name: dependencies[name] for name in request.roots}
            selection_key = tpkg.key(dict(request.selection, dependencies=dependencies))
            return Build(tpkg.key(dict(selection=selection_key, sdk=sdk['exact'])),
                         selection_key, dependencies, {}, {})
        selection_key = tpkg.key(dict(request.selection, dependencies=dependencies))
        host_path = host_tool_path(recipe)
        host_tools = {name: dict(path=path, sha256=tpkg.file_hash(Path(path)))
                      for name in recipe.get('host_tools', ['make'])
                      if (path := shutil.which(name, path=host_path))}
        host_cc = os.environ.get('HOST_CC', 'gcc')
        sdk_tools = dict(sdk['tools'])
        if 'TUNIX_CC' in os.environ:
            sdk_tools['cc'] = os.environ['TUNIX_CC']
        tool_inputs = {'HOST_CC': host_cc, **sdk_tools}
        if (recipe.get('cxx') or recipe.get('build_system') in ('meson', 'cargo')
                or 'pgo' in recipe.get('optimization', {})):
            # Use a matched pair: mixing the C SDK wrapper and target G++
            # makes CMake propagate host GCC's implicit search paths to C++.
            target = sdk['profile']['target']
            cross_tools = [('CROSS_CC', 'gcc')]
            if recipe.get('cxx'):
                cross_tools.append(('CROSS_CXX', 'g++'))
            for role, suffix in cross_tools:
                name_on_path = target + '-' + suffix
                tool_inputs[role] = (os.environ.get('TUNIX_' + role) or shutil.which(name_on_path)
                                     or str(ROOT / 'build/gnu-cross/prefix/bin' / name_on_path))
            if request.selection.get('optimization', {}).get('lto') == 'full':
                for key, path in optimization.cross_tools(tool_inputs['CROSS_CC'], target).items():
                    tool_inputs['CROSS_' + key] = path
        for role, command in tool_inputs.items():
            words = shlex.split(command)
            path = shutil.which(words[0]) if words else None
            tool_inputs[role] = dict(command=command, path=path,
                                     sha256=tpkg.file_hash(Path(path)) if path else None)
        if recipe.get('build_system') in ('cargo', 'firefox'):
            tool_inputs['RUST'] = rust_products.cross_tools()
        # A semantic break can require a new link even with byte-identical
        # supplier files. Include it in exact provenance as well as admission.
        revisions = {name: self.resolver.choices[name].interface['revision'] for name in dependencies}
        key = tpkg.key(dict(selection=selection_key, sdk=sdk['exact'], host_tools=host_tools,
                             dependency_revisions=revisions,
                             tools=tool_inputs,
                             framework=[tpkg.file_hash(Path(__file__).with_name(module))
                                        for module in ('ports.py', 'port_sources.py', 'port_inputs.py',
                                                       'port_contracts.py', 'tpkg_abi.py', 'port_notices.py',
                                                       'port_optimization.py', 'feedback.py')]))
        return Build(key, selection_key, dependencies, host_tools, tool_inputs)

    def build_port(self, request, build, sdk, dependency_records, interfaces, *, instrument=None):
        name, directory, recipe = request.name, request.directory, request.recipe
        inputs, selection = request.source, request.selection
        source_name = recipe['name']
        provenance = None
        if recipe.get('build_system') == 'llvm':
            source = llvm_build.source(self)
        elif recipe.get('build_system') == 'native-product':
            source, provenance = self.native_product(name, directory, selection, inputs.spec)
        else:
            source, _ = self.prepare(source_name, inputs)
        # Each port gets an isolated dependency view. Adding a later port must
        # not change an earlier port's cache key or retain obsolete libraries.
        view = self.work / 'sdk' / name
        profile = selection.get('optimization', {}).get('pgo')
        counters = None
        generation = build.key
        if profile:
            if instrument:
                raise ValueError('cannot train a feedback build')
            folder, generation = self.profiles.verified(name, profile, sdk, build)
            counters = folder / 'counters'
        # Recreate, never reuse, the instrumented path. In particular no
        # generated object or training support code can enter the release.
        output = self.work / 'build' / (name + '-' + generation[:20])
        if view.exists():
            shutil.rmtree(view)
        view.parent.mkdir(exist_ok=True)
        shutil.copytree(self.sdk, view, symlinks=True)
        for dependency in dependency_records:
            merge(self.build / 'packages' / dependency['name'] / 'root', view / 'sysroot',
                  owner=dependency['name'], skip_info_index=True, expected_files=dependency['files'])
        package = self.build / 'packages' / name
        package.parent.mkdir(exist_ok=True)
        with tempfile.TemporaryDirectory(prefix=name + '-', dir=package.parent) as temporary:
            stage = Path(temporary)
            with ExitStack() as scope:
                args = None
                if profile or instrument:
                    if counters:
                        scope.enter_context(feedback.consumption(counters))
                    args = feedback.options(output, view, build.tool_inputs,
                                            optimization.backend(recipe), counters)
                opened = scope.enter_context(port_inputs.observe(view / 'sysroot', dependency_records,
                                                                sdk['headers']))
                manifest = self.compile_port(request, build, sdk, view, source, provenance, stage,
                                             output, args)
            if instrument:
                # No publication, cache lookup or replacement of a live package.
                from port_training import link_client
                link_client(self.sdk, view, output, stage / 'root', recipe)
                (stage / 'root').rename(instrument)
                if os.environ.get('TPKG_KEEP_WORK') != '1':
                    shutil.rmtree(output)
                    shutil.rmtree(view)
                return
            if profile:
                feedback.check_release(stage / 'root')
            if not manifest.get('standalone_static') and not port_contracts.packaged_product(manifest):
                headers = port_inputs.selection(sdk['headers'], opened)
                if headers['paths']:
                    manifest['sdk_headers'] = headers
            notice = port_notices.collect(recipe, inputs.spec, source, stage / 'root')
            if recipe.get('build_system') == 'cargo':
                notice += '\n\n' + (stage / 'cargo-notices').read_text()
                (stage / 'cargo-notices').unlink()
            self.publish_outputs(stage, manifest, recipe, dependency_records, interfaces, opened, notice)

        # Only a complete publication (including all split outputs) makes
        # these two private trees disposable. Keep failed builds for diagnosis.
        if self.cache and os.environ.get('TPKG_KEEP_WORK') != '1':
            for scratch in (view, output):
                if scratch.is_dir():
                    shutil.rmtree(scratch)

    def compile_port(self, request, build, sdk, view, source, provenance, stage, output, args):
        name, directory, recipe = request.name, request.directory, request.recipe
        inputs = request.source
        tool_inputs = build.tool_inputs
        enabled = request.selection.get('features', {})
        standalone = request.selection.get('standalone_static', False)
        environment = self.environment(recipe, directory, view)
        options = request.selection.get('optimization') or optimization.policy(recipe, sdk['profile'])
        optimization.configure(view, recipe, options, tool_inputs, environment, args)

        def frontend(role):
            return optimization.compiler(output, role, tool_inputs, sdk['profile']['target'],
                                         environment['MAKEFLAGS'], options, args)

        if output.exists():
            shutil.rmtree(output)
        output.parent.mkdir(exist_ok=True)
        system = recipe.get('build_system', 'configure')
        ninja_jobs = []  # Ninja >= 1.13 joins GNU Make's FIFO jobserver.
        if 'jobserver-auth=fifo:' not in environment['MAKEFLAGS']:
            explicit = re.search(r'(?:^| )-j([0-9]+)', environment['MAKEFLAGS'])
            ninja_jobs = ['-j', explicit[1] if explicit else '1']
        if system in ('make', 'configure-in-tree', 'openssl'):
            # Vim and similar projects require a writable source-layout build.
            # Configure the private copy, never the checksummed prepared tree.
            shutil.copytree(source, output, symlinks=True)
        else:
            output.mkdir()
        def run(command):
            print('+ ' + shlex.join(command), flush=True)
            # Upstream mkdir/install defaults must not depend on the developer
            # shell umask. Preserve explicitly requested private directory modes.
            subprocess.run(command, cwd=output, env=environment, check=True, close_fds=False, umask=0o022)
        if system in ('configure', 'configure-in-tree'):
            if recipe.get('cxx'):
                # Autoconf can otherwise silently fall back to the host C++ compiler.
                environment['CXX'] = shlex.join([frontend('CROSS_CXX'),
                                                 f"--sysroot={view / 'sysroot'}", '-shared-libgcc'])
                environment['CXXFLAGS'] = environment['CFLAGS']
            host = subprocess.check_output(shlex.split(environment['CC_FOR_BUILD']) + ['-dumpmachine'], text=True).strip()
            run([str((output if system == 'configure-in-tree' else source) / 'configure'), '--build=' + host, '--host=x86_64-unknown-tunix',
                 '--prefix=/usr', '--bindir=/usr/bin', '--sbindir=/usr/sbin', '--libdir=/usr/lib',
                 *recipe.get('configure_args', [])])
        elif system == 'configure-simple':
            # GNU ed's small configure consumes assignments as arguments and
            # deliberately resets environment CC/CFLAGS. Do not use host gcc.
            run([str(source / 'configure'), '--prefix=/usr', '--bindir=/usr/bin',
                 *[key + '=' + environment.get(key, '')
                   for key in ('CC', 'CPPFLAGS', 'CFLAGS', 'LDFLAGS')],
                 *recipe.get('configure_args', [])])
        elif system in ('cmake', 'cmake-ninja'):
            # Cross-configure with the SDK, and search for headers and
            # libraries only in the isolated dependency view.
            cxx_args = []
            if recipe.get('cxx'):
                for role, language in [('CROSS_CC', 'C'), ('CROSS_CXX', 'CXX')]:
                    cxx_args.append('-DCMAKE_' + language + '_COMPILER=' + frontend(role))
                if options['lto'] == 'full':
                    cxx_args.append('-DCMAKE_NM=' + environment['NM'])
            if recipe.get('qt_host_tools'):
                import qt_host
                # Generators run on this host and are independent of the target
                # SDK. Share the pinned, locked prefix across build profiles.
                host_root = self.cache.directory / 'host-tools' if self.cache else self.build
                prefix = qt_host.prepare(host_root, request.generator_cache['qt_generators'],
                                         recipe['qt_host_tools'], ninja_jobs)
                cxx_args.extend(['-DQT_HOST_PATH=' + str(prefix),
                                 '-DPKG_CONFIG_EXECUTABLE=' + str(view / 'bin' / environment['PKG_CONFIG'])])
                if recipe.get('qt_linguist'):
                    import qt_linguist
                    tools, source_key = self.prepare('qt6-l10n-tools')
                    pins = request.generator_cache['qt_linguist']
                    if source_key != pins['source']:
                        raise ValueError('Qt translation source changed during build')
                    lrelease = qt_linguist.prepare(host_root, pins, tools, prefix, ninja_jobs)
                    cxx_args.append('-DTUNIX_LRELEASE=' + str(lrelease))
            generator = 'Ninja' if system == 'cmake-ninja' else 'Unix Makefiles'
            run(['cmake', '-S', str(source), '-B', '.', '-G', generator, *cxx_args,
                 '-DCMAKE_TOOLCHAIN_FILE=' + str(view / 'cmake/tunix-toolchain.cmake'),
                 '-DCMAKE_AR=' + str(view / 'bin' / environment['AR']),
                 '-DCMAKE_RANLIB=' + str(view / 'bin' / environment['RANLIB']),
                 '-DCMAKE_FIND_ROOT_PATH=' + environment['TUNIX_SYSROOT'],
                 '-DCMAKE_PREFIX_PATH=/usr',
                 '-DCMAKE_FIND_ROOT_PATH_MODE_PROGRAM=NEVER',
                 '-DCMAKE_FIND_ROOT_PATH_MODE_LIBRARY=ONLY',
                 '-DCMAKE_FIND_ROOT_PATH_MODE_INCLUDE=ONLY',
                 '-DCMAKE_FIND_ROOT_PATH_MODE_PACKAGE=ONLY',
                 '-DCMAKE_INSTALL_PREFIX=/usr', '-DCMAKE_INSTALL_LIBDIR=lib',
                 *recipe.get('configure_args', [])])
            if system == 'cmake-ninja':
                run(['ninja', *ninja_jobs, *recipe.get('make_args', [])])
        elif system == 'meson':
            # Meson's wrap resolver may create subprojects/.wraplock even
            # when fallback downloads are disabled. Keep prepared sources
            # immutable for verified rebuilds and lock replay.
            meson_source = source
            if (source / 'subprojects').is_dir():
                meson_source = output / 'source'
                shutil.copytree(source, meson_source, symlinks=True)
            compilers = {'c': frontend('CROSS_CC')}
            if recipe.get('cxx'):
                compilers['cpp'] = frontend('CROSS_CXX')
            flags = [f"--sysroot={view / 'sysroot'}", *shlex.split(environment['CFLAGS'])]
            ldflags = [flags[0], *shlex.split(environment['LDFLAGS'])]
            # The Tunix G++ driver can otherwise choose hidden static libgcc
            # helpers already imported by libstdc++.so during Meson link probes.
            cpp_ldflags = [*ldflags, '-shared-libgcc'] if recipe.get('cxx') else ldflags
            binaries = dict(compilers, ar=str(view / 'bin' / environment['AR']),
                            strip=str(view / 'bin' / environment['STRIP']))
            binaries['pkg-config'] = str(view / 'bin' / environment['PKG_CONFIG'])
            sections = {
                'binaries': binaries,
                'host_machine': dict(system='tunix', cpu_family='x86_64', cpu='x86_64', endian='little'),
                'properties': dict(needs_exe_wrapper=True, sys_root=str(view / 'sysroot'),
                                   pkg_config_libdir=[str(view / 'sysroot/usr/lib/pkgconfig')]),
                'built-in options': dict(c_args=flags, cpp_args=flags, c_link_args=ldflags, cpp_link_args=cpp_ldflags),
            }
            cross = output / 'tunix.ini'
            cross.write_text('\n'.join(f'[{name}]\n' + '\n'.join(
                f'{key} = {value!r}' if not isinstance(value, bool) else f'{key} = {str(value).lower()}'
                for key, value in fields.items()) for name, fields in sections.items()) + '\n')
            # Host generators use Meson's native compiler and Python. Audit
            # cross links and never arrange to execute target code on the host.
            environment.pop('CFLAGS')
            environment.pop('LDFLAGS')
            run(['meson', 'setup', 'meson', str(meson_source), '--cross-file', str(cross),
                 '--prefix=/usr', '--libdir=lib', '--wrap-mode=nofallback',
                 *recipe.get('configure_args', [])])
            run(['ninja', '-C', 'meson', *ninja_jobs, *recipe.get('make_args', [])])
        elif system == 'cargo':
            cross = tool_inputs['RUST']
            cc = tool_inputs['CROSS_CC']['path']
            if not cc or 'install_files' not in recipe:
                raise ValueError('Cargo ports need the Tunix GCC cross compiler and install_files')
            run([sys.executable, '-B', str(ROOT / 'tools/rust/cargo_port.py'),
                 str(source), str(directory), str(view), cc, cross['path'], cross['cargo'],
                 str(stage / 'cargo-notices')])
        elif system == 'openssl':
            run(['perl', 'Configure', '--prefix=/usr', '--libdir=lib',
                 '--openssldir=/etc/ssl', *recipe.get('configure_args', [])])
        elif system not in ('make', 'data', 'gcc-product', 'native-product', 'llvm', 'firefox'):
            raise ValueError('unsupported build system: ' + system)
        if system == 'data' and 'install_files' not in recipe:
            raise ValueError('data recipe requires explicit install_files: ' + name)
        make_tools = []
        if system == 'make' and recipe.get('cxx'):
            for role, variable in [('CROSS_CC', 'CC'), ('CROSS_CXX', 'CXX')]:
                make_tools.append(f"{variable}={shlex.quote(frontend(role))} --sysroot={shlex.quote(str(view / 'sysroot'))}")
            make_tools.extend(key + '=' + environment[key] for key in ('AR', 'RANLIB', 'NM'))
        if system not in ('meson', 'cmake-ninja', 'data', 'cargo', 'firefox', 'llvm', 'gcc-product', 'native-product'):
            run(['make', *make_tools, *recipe.get('make_args', [])])
        payload = stage / 'root'
        payload.mkdir()
        if system == 'llvm':
            scripts = ROOT / 'tools/llvm'
            prefix = Path(tool_inputs['CROSS_CC']['path']).parent.parent
            run([str(scripts / 'native.sh'), str(source), str(llvm_build.prepare(self)), str(prefix), llvm_build.jobs()])
            run([sys.executable, '-B', str(scripts / 'install.py'), 'native', str(payload)])
        elif system == 'firefox':
            cross = tool_inputs['RUST']
            cc = tool_inputs['CROSS_CC']['path']
            if not cc:
                raise ValueError('Firefox requires the Tunix GCC cross compiler')
            if enabled.get('clang'):
                environment['TUNIX_FIREFOX_LLVM'] = str(llvm_build.prepare(self))
            else:
                environment.pop('TUNIX_FIREFOX_LLVM', None)
            run([sys.executable, '-B', str(ROOT / 'tools/firefox/build.py'), str(source),
                 str(directory), str(view), cc, cross['path'], cross['cargo'], str(payload)])
        elif system in ('gcc-product', 'native-product'):
            shutil.copytree(source, payload, symlinks=True, dirs_exist_ok=True)
        elif system == 'meson':
            run(['meson', 'install', '-C', 'meson', '--destdir', str(payload), '--no-rebuild',
                 *recipe.get('install_args', [])])
        elif system == 'cmake-ninja' and 'install_files' not in recipe:
            environment['DESTDIR'] = str(payload)
            run(['cmake', '--install', '.', *recipe.get('install_args', [])])
            environment.pop('DESTDIR')
        elif 'install_files' in recipe:
            # Reduced existing ports can declare their supported payload
            # instead of upstream install rules building extra examples.
            for entry in recipe['install_files']:
                relative = Path(entry['to'])
                if relative.is_absolute() or '..' in relative.parts:
                    raise ValueError('invalid install destination: ' + str(relative))
                target = payload / relative
                target.parent.mkdir(parents=True, exist_ok=True)
                shutil.copyfile((source if entry.get('source') else output) / entry['from'], target)
                target.chmod(int(entry.get('mode', '644'), 8))
            for installed in payload.rglob('*'):
                if installed.is_dir():
                    installed.chmod(0o755)
        else:
            run(['make', *make_tools, 'DESTDIR=' + str(payload), 'PREFIX=/usr', *recipe.get('install_args', []), recipe.get('install_target', 'install')])
        # Trusted, explicit host tools can generate package data (notably
        # terminfo) after cross-install. Never run a target-side generator.
        substitutions = dict(destdir=str(payload), source=str(source),
                             recipe=str(directory), output=str(output), sdk=str(view))
        if system == 'data' and recipe.get('qt_host_tools'):
            # Resource-only packages need rcc, never a target sysroot or compiler.
            import qt_host
            host_root = self.cache.directory / 'host-tools' if self.cache else self.build
            substitutions['qt_host'] = str(qt_host.prepare(
                host_root, request.generator_cache['qt_generators'], recipe['qt_host_tools'], ninja_jobs))
        for command in recipe.get('install_commands', []):
            if not isinstance(command, list) or not command or not all(isinstance(a, str) for a in command):
                raise ValueError('invalid install command: ' + name)
            run([argument.format_map(substitutions) for argument in command])
        # The Info menu is an assembly output, never owned by a package.
        info_index = payload / 'usr/share/info/dir'
        if not any(parent.is_symlink() for parent in info_index.parents if parent != payload):
            if info_index.is_file() and not info_index.is_symlink():
                info_index.unlink()
        static_runtime = audit_payload(payload, efi_modules=(name == 'grub'))
        selection_key = build.selection_key
        if static_runtime and not standalone:
            selection_key = tpkg.key(dict(selection=selection_key, runtime=sdk['static_runtime']))
        if standalone and not static_runtime:
            raise ValueError('standalone static variant has no audited static payload: ' + name)
        files = inventory(payload)
        manifest = dict(version=tpkg.FORMAT, format='tpkg', **tpkg.identity(dict(recipe, name=name)),
                        build_key=build.key, request_key=tpkg.key(request.selection),
                        selection_key=selection_key,
                        static_runtime=sdk['static_runtime'] if static_runtime else None,
                        source_key=inputs.key, source=inputs.spec,
                        patches=[dict(name=patch.name, sha256=tpkg.file_hash(patch)) for patch in inputs.patches],
                        target=sdk['target'],
                        profile=sdk['profile'], tool_inputs=tool_inputs, runtime_dependencies=self.runtime_relations(recipe),
                        build_dependencies=tpkg.relations(recipe, 'build_dependencies'),
                        dependency_payloads=build.payloads, sdk=sdk['exact'], host_tools=build.host_tools,
                        features=enabled, files=files, optimization=options)
        if standalone:
            manifest['standalone_static'] = True
        if 'capability_profiles' in recipe:
            declarations = recipe['capability_profiles']
            if not isinstance(declarations, list):
                raise ValueError('capability_profiles must be an array of declarations')
            for declaration in declarations:
                required = {'name', 'entry', 'launcher_uid', 'uid', 'gid', 'family', 'port'}
                optional = {'grants', 'modules', 'arguments'}
                if (not isinstance(declaration, dict) or not required <= declaration.keys()
                        or declaration.keys() - required - optional):
                    raise ValueError('invalid capability profile declaration')
                for field in optional & declaration.keys():
                    if not isinstance(declaration[field], list) or not all(isinstance(v, str) for v in declaration[field]):
                        raise ValueError('profile ' + field + ' must be an array of strings')
                entry = declaration['entry']
                if not isinstance(entry, str) or not entry.startswith('/') or files.get(entry[1:], {}).get('kind') != 'file':
                    raise ValueError('profile entry must name an installed regular file')
            manifest['capability_profiles'] = declarations
        for field in ('runtime_requirements', 'provides', 'conflicts', 'breaks',
                      'replaces', 'replaces_files', 'config_files'):
            if field not in recipe:
                continue
            values = recipe[field]
            if not isinstance(values, list) or any(not isinstance(v, str) or not v for v in values):
                raise ValueError('invalid package metadata ' + field)
            if field == 'config_files':
                if any(files.get(v, {}).get('kind') != 'file' for v in values):
                    raise ValueError('config_files must name regular payload files')
            manifest['runtime_dependencies' if field == 'runtime_requirements' else field] = list(values)
        if provenance is not None:
            manifest['native_product'] = provenance
        return manifest

    def assemble(self, runtime, selected):
        packages = self.build / 'packages'
        self.assemble_payloads({
            name: (self.resolver.choices[name].installed(), packages / name / 'root')
            for name in runtime
        }, selected)

    def check_interfaces(self, runtime):
        tpkg.check_versions({name: record for name, (record, _) in runtime.items()})
        interfaces = {name: manifest['interfaces'] for name, (manifest, _) in runtime.items()
                      if 'interfaces' in manifest}
        interfaces['@runtime'] = abi.runtime_interface(self.sdk / 'sysroot/lib/libc.so.1')
        abi.check_runtime(interfaces)

    def assemble_payloads(self, runtime, selected):
        self.check_interfaces(runtime)
        stage = self.build / 'ports-root'
        with tempfile.TemporaryDirectory(dir=self.build) as temporary:
            assembled = Path(temporary) / 'root'
            assembled.mkdir()
            owners = {}
            # Static recovery does not depend on these runtime libraries.
            # Dynamic disk applications use the SDK's matching interpreter.
            (assembled / 'lib').mkdir()
            (assembled / 'lib').chmod(0o755)
            owners['lib'] = ['@sdk']
            for name in abi.RUNTIME_FILES:
                artifact = self.sdk / 'sysroot/lib' / name
                if artifact.exists():
                    shutil.copyfile(artifact, assembled / 'lib' / name)
                    (assembled / 'lib' / name).chmod(0o755)
                    owners['lib/' + name] = ['@sdk']
            license_tree = self.sdk / 'sysroot/usr/share/licenses/tunix-runtime'
            if license_tree.exists():
                target = assembled / 'usr/share/licenses/tunix-runtime'
                target.parent.mkdir(parents=True, exist_ok=True)
                shutil.copytree(license_tree, target)
                for parent in target.parents:
                    if parent == assembled:
                        break
                    parent.chmod(0o755)
                for path in target.rglob('*'):
                    owners[str(path.relative_to(assembled))] = ['@sdk']
            for name, (manifest, root) in runtime.items():
                merge(root, assembled, owners, name,
                      skip_info_index=True, expected_files=manifest['files'])
            generate_info_index(assembled, owners)
            from tpkg_image import ASSEMBLY
            if os.path.lexists(assembled / ASSEMBLY):
                raise ValueError('package uses the reserved image inventory path')
            atomic_json(assembled / ASSEMBLY,
                        dict(version=1, owners=owners, requested=selected,
                             packages=[manifest for manifest, _ in runtime.values()]))
            if stage.exists():
                shutil.rmtree(stage)
            assembled.rename(stage)
            atomic_json(self.build / 'ports-ownership.json', owners)
        print('Assembled selected ports: ' + str(stage))

    def execute(self, action, names, binary_only=False, exact=False):
        self._names = self.recipe_index()
        try:
            return self.run(action, names, binary_only, exact)
        finally:
            self._names = None
            self._providers = None

    def run(self, action, names, binary_only, exact):
        selected = list(names)
        if action == 'test':
            for name in names:
                selected.extend(self.checked_dependencies(self.recipe(name)[0], 'test_dependencies'))
        runtime = self.plan(selected, runtime_only=True)
        full = action in ('fetch', 'build', 'test', 'resolve') or exact
        order = self.plan(selected) if full else runtime
        if self.features and {self.binary_name(name) for name, _ in self.features} - set(self.plan(selected)):
            raise ValueError('feature override does not apply to the selected ports')
        if action == 'fetch':
            for name in order:
                if not self.recipe(name)[0].get('output'):
                    source, _ = self.prepare(self.recipe(name)[0]['name'])
                    print(source)
            return
        if not (self.sdk / 'sdk.json').exists():
            raise ValueError('build the SDK first: make sdk')
        if order and self.cache and not shutil.which('zstd'):
            raise ValueError('missing build-host tool: zstd (required for .tpkg artifacts)')
        sdk = self.sdk_inputs()
        if self.profiles.trials:
            self.profiles.trials = {self.training_source(port) for port in self.profiles.trials}
            if '-flto' not in sdk['profile']['flags']:
                raise ValueError('a PGO candidate requires a production SDK')
        if action == 'optimization':
            return self.report_optimization(sdk, names)
        self.order, self.runtime = order, runtime
        # Promotion verifies an existing build and its suppliers. Building a
        # replacement during that check would invalidate the qualification.
        self.resolver = Resolver(self, sdk, inventory, exact=exact or action in ('test', 'build'),
                                 binary_only=binary_only or action == 'promote',
                                 planning=action == 'plan')
        if action in ('train', 'sample', 'promote', 'unpin'):
            from port_training import workflow
            return workflow(self, sdk, action, names)
        if action == 'plan':
            self.resolver.report(order)
            return
        for name in order:
            self.resolver.ensure(name)
        if action in ('stage', 'test'):
            self.assemble(runtime, [self.binary_name(name) for name in selected])
        elif action in ('runtime', 'resolve'):
            self.resolver.check_runtime()
        if action == 'test':
            for name in names:
                recipe, _ = self.recipe(name)
                runner = recipe.get('guest_test')
                if not runner:
                    raise ValueError('no guest-test runner declared for port: ' + name)
                subprocess.run([part.replace('{build}', str(self.build)).replace('{sdk}', str(self.sdk))
                                for part in runner], cwd=ROOT, check=True, close_fds=False)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('action', choices=('list', 'optimization', 'train', 'sample', 'promote',
                                           'unpin', 'fetch', 'build', 'resolve', 'test', 'stage',
                                           'plan'))
    parser.add_argument('--port', action='append', default=[])
    parser.add_argument('--build-dir', type=Path, default=Path('build'))
    parser.add_argument('--sdk', type=Path)
    parser.add_argument('--feature', action='append', default=[])
    cache_home = Path(os.environ.get('XDG_CACHE_HOME') or Path.home() / '.cache')
    parser.add_argument('--cache-dir', type=Path, default=os.environ.get('TPKG_CACHE_DIR') or cache_home / 'tunix/tpkg')
    parser.add_argument('--binary-only', action='store_true', help='stage using compatible cached packages')
    parser.add_argument('--exact', action='store_true', help='stage only exact SDK and toolchain builds')
    args = parser.parse_args()
    if (args.binary_only or args.exact) and args.action not in ('stage', 'plan', 'resolve', 'sample'):
        parser.error('--binary-only and --exact require stage, plan, resolve or sample')
    ports = Ports(args.build_dir, args.sdk, cache=args.cache_dir, features=args.feature)
    if args.action == 'list':
        for name in ports.names():
            print(name)
        return
    if not args.port and args.action not in ('stage', 'plan', 'optimization'):
        parser.error('select a port with --port (Make: PORT=name)')
    with (ports.work / 'workflow.lock').open('a') as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        if args.action == 'fetch':
            ports.execute(args.action, args.port)
        else:
            with ports.sdk.with_name(ports.sdk.name + '.lock').open('a') as sdk_lock:
                fcntl.flock(sdk_lock, fcntl.LOCK_SH)
                ports.execute(args.action, args.port, args.binary_only, args.exact)


if __name__ == '__main__':
    try:
        main()
    except (OSError, ValueError, KeyError, tarfile.TarError, zipfile.BadZipFile,
            subprocess.CalledProcessError) as error:
        raise SystemExit('Port workflow failed: ' + str(error))
