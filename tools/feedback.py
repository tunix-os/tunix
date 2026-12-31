# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Content-addressed GCC profiles for explicitly trained target builds.

An activated profile selects a different producer, never a different ABI.
Selection reads a small pin. Only a source build needs the counter files.
The portable tpkg lock already binds the resulting binary and its provenance.
"""

from collections import defaultdict
from contextlib import contextmanager
import json
import mmap
import os
from pathlib import Path
import shutil
import struct
import subprocess
import tempfile

import port_inputs
import tpkg

ROOT = Path(__file__).resolve().parents[1]
WORKLOADS = ROOT / 'tests/optimization'
GUEST = '/tmp/tunix-pgo'
FORMAT = 1


def workload(recipe):
    return WORKLOADS / recipe['optimization']['pgo']['training']


def identity(selection, recipe):
    """Bind feedback to the source, target, feature set and reviewed workload."""
    description = recipe['optimization']['pgo']
    path = workload(recipe)
    if not (path / 'run.sh').is_file():
        raise ValueError('missing training workload: ' + description['training'])
    return dict(version=FORMAT, **description, inputs=tpkg.key(selection),
                workload=port_inputs.checkout_pins(path)[0])


def build_inputs(sdk, build):
    """A binary hit needs no compiler. Reusing raw counters does."""
    compilers = {role: tool['sha256'] for role, tool in build.tool_inputs.items()
                 if role in ('cc', 'CROSS_CC', 'CROSS_CXX')}
    return dict(compilers=compilers, headers=tpkg.key(sdk['headers']),
                dependencies=tpkg.key(build.payloads))


def check_release(root):
    """No training runtime or raw counters in a released binary or archive."""
    marker = (GUEST + '/%p').encode()
    for path in root.rglob('*'):
        if path.is_symlink() or not path.is_file():
            continue
        if path.suffix in ('.gcda', '.gcno'):
            raise ValueError('unexpected GCC counters: ' + str(path))
        with path.open('rb') as source:
            if not source.read(8).startswith((b'\x7fELF', b'!<arch>')):
                continue
            with mmap.mmap(source.fileno(), 0, access=mmap.ACCESS_READ) as data:
                if data.find(marker) >= 0:
                    raise ValueError('instrumented release binary: ' + str(path))


def counters(folder):
    """Reject stale or truncated output even when extraction returned success."""
    if folder.is_symlink() or not folder.is_dir():
        raise ValueError('missing GCC profile directory: ' + str(folder))
    result = {}
    for item in folder.iterdir():
        if item.is_symlink() or not item.is_file() or item.suffix != '.gcda':
            raise ValueError('unexpected profile entry: ' + item.name)
        with item.open('rb') as stream:
            # GCC 15, little-endian target. The object summary precedes
            # the function records. Empty compilation units can have no arcs.
            header = stream.read(32)
            if (len(header) != 32 or header[:4] != b'adcg'
                    or struct.unpack_from('<II', header, 16) != (0xa1000000, 8)
                    or not int.from_bytes(header[24:28], 'little')):
                raise ValueError('bad GCC counter header: ' + item.name)
            # A normal gcda stream ends with an explicit zero record.
            end = stream.seek(0, os.SEEK_END)
            if end < 36 or end % 4 or stream.seek(-4, os.SEEK_END) != end - 4 or any(stream.read(4)):
                raise ValueError('truncated GCC counters: ' + item.name)
        result[item.name] = tpkg.file_hash(item)
    if not result:
        raise ValueError('empty GCC training output')
    return result


def merge(groups, destination, gcov='gcov-tool'):
    """Merge only matching compilation units, including partial DSO coverage.

    A browser, JS shell and graphics probe may share just a subset of their
    libraries. GCC 15's gcov-tool can misinterpret unmatched top-N counters.
    Preserve singleton bytes and reduce each common set in a balanced tree.
    """
    by_file = defaultdict(list)
    for folder in sorted(groups.iterdir()):
        if not folder.name.isdecimal() or folder.is_symlink():
            raise ValueError('unexpected GCC profile directory: ' + folder.name)
        for name in counters(folder):
            by_file[name].append(folder)
    if not by_file:
        raise ValueError('no training processes produced counters')
    batches = defaultdict(list)
    for name, sources in by_file.items():
        batches[tuple(sources)].append(name)

    with tempfile.TemporaryDirectory(dir=destination.parent) as work:
        result = Path(work) / 'combined'
        result.mkdir()
        for sources, names in batches.items():
            if len(sources) == 1:
                for name in names:
                    os.link(sources[0] / name, result / name)
                continue
            folders = []
            for source in sources:
                subset = Path(tempfile.mkdtemp(dir=work))
                for name in names:
                    os.link(source / name, subset / name)
                folders.append(subset)
            while len(folders) > 1:
                merged = []
                for left, right in zip(folders[::2], folders[1::2]):
                    pair = Path(tempfile.mkdtemp(dir=work))
                    tool = subprocess.run([gcov, 'merge', left, right, '-o', pair],
                                          capture_output=True, text=True)
                    if tool.returncode or tool.stderr:
                        raise ValueError(f'gcov-tool merge failed ({tool.returncode}): ' +
                                         tool.stderr + tool.stdout)
                    merged.append(pair)
                    shutil.rmtree(left)
                    shutil.rmtree(right)
                folders = merged + (folders[-1:] if len(folders) % 2 else [])
            for name in names:
                (folders[0] / name).rename(result / name)
        if counters(result).keys() != by_file.keys():
            raise ValueError('incomplete merged profiles')
        result.rename(destination)


class Store:
    """Individual training runs stay private until the operator accepts a result."""

    def __init__(self, cache, build, mode, directory=None):
        self.cache = cache.directory / 'profiles' if cache else None
        self.workspace = tpkg.key(str(build / 'feedback'))
        self.work = Path(directory).resolve() if directory else build / 'feedback'
        self.enabled = mode != '0'
        self.trials = set() if mode in ('auto', '0') else set(mode.split(','))
        self.training = None
        if any(not tpkg.TOKEN.fullmatch(item) or item in ('auto', '0') for item in self.trials):
            raise ValueError('TPKG_PGO must be auto, 0 or comma-separated candidate names')

    def candidate(self, name):
        return self.work / name

    def unpin(self, selection, recipe):
        """Restore ordinary LTO for this exact workload and target, preserving locks."""
        if not self.cache:
            raise ValueError('profile selection requires a tpkg cache')
        path = self.cache / 'active' / tpkg.key(identity(selection, recipe))
        path.unlink(missing_ok=True)

    def location(self, name, profile):
        if name in self.trials:
            return self.candidate(name)
        return self.cache / 'objects' / profile['digest']

    def pin(self, name, recipe, selection):
        """Look up the producer pin without touching gcda or running a tool."""
        if not self.enabled or name == self.training or 'pgo' not in recipe.get('optimization', {}):
            return None
        key = identity(selection, recipe)
        if name in self.trials:
            path = self.candidate(name) / 'profile.json'
            if not path.is_file():
                raise ValueError('no candidate, run port-train for ' + name)
            record = json.loads(path.read_bytes())
            if not isinstance(record, dict) or record.get('identity') != key:
                raise ValueError('stale training candidate: ' + name)
            digest = tpkg.key(record)
        elif self.cache:
            path = self.cache / 'active' / tpkg.key(key)
            if not path.is_file():
                return None
            digest = path.read_text().strip()
        else:
            return None
        if not tpkg.SHA256.fullmatch(digest):
            raise ValueError('invalid training pin: ' + name)
        return dict(**key, digest=digest)

    def record(self, identity, sdk, build, folder):
        # GCC includes the unremapped DECL_SOURCE_LOCATION of functions in
        # coverage checksums. In particular generated sources need the very
        # same build path on both passes. Bind raw counters to that workspace.
        # No local path or tool is required to consume a finished package.
        return dict(identity=identity, inputs=build_inputs(sdk, build),
                    workspace=self.workspace, generation=build.key,
                    counters=tpkg.key(counters(folder)))

    def verified(self, name, profile, sdk, build):
        folder = self.location(name, profile)
        path = folder / 'profile.json'
        if not path.is_file():
            raise ValueError('missing training data for ' + name + ', retrain or use TPKG_PGO=0')
        record = json.loads(path.read_bytes())
        if (not isinstance(record, dict) or tpkg.key(record) != profile['digest']
                or record.get('identity') != {k: v for k, v in profile.items() if k != 'digest'}
                or record.get('workspace') != self.workspace
                or not isinstance(record.get('generation'), str)
                or not tpkg.SHA256.fullmatch(record['generation'])
                or record.get('inputs') != build_inputs(sdk, build)
                or record.get('counters') != tpkg.key(counters(folder / 'counters'))):
            raise ValueError('changed training inputs for ' + name + ', retrain or use TPKG_PGO=0')
        return folder, record['generation']

    def promote(self, name, profile, sdk, build):
        """Publish immutable counters before atomically switching the selection."""
        if not self.cache or name not in self.trials:
            raise ValueError('profile promotion requires a candidate and a tpkg cache')
        source, _ = self.verified(name, profile, sdk, build)
        key = tpkg.key({k: v for k, v in profile.items() if k != 'digest'})
        target = self.cache / 'objects' / profile['digest']
        target.parent.mkdir(parents=True, exist_ok=True)
        active = self.cache / 'active' / key
        active.parent.mkdir(parents=True, exist_ok=True)
        with tempfile.TemporaryDirectory(dir=self.cache) as tmp:
            if not target.exists():
                staged = Path(tmp) / 'object'
                staged.mkdir()
                shutil.copytree(source / 'counters', staged / 'counters')
                shutil.copyfile(source / 'profile.json', staged / 'profile.json')
                staged.rename(target)
            manifest = target / 'profile.json'
            if (tpkg.key(json.loads(manifest.read_bytes())) != profile['digest']
                    or counters(target / 'counters') != counters(source / 'counters')):
                raise ValueError('invalid profile already in the cache')
            pointer = Path(tmp) / 'active'
            pointer.write_text(profile['digest'] + '\n')
            pointer.replace(active)


@contextmanager
def consumption(folder):
    """Verify that every collected counter was opened during the clean build."""
    entries = {path.name: {'kind': 'file'} for path in folder.iterdir()}
    with port_inputs.observe(folder, [], entries) as opened:
        yield
    if not entries or not opened or None in opened:
        raise ValueError('no verified profile reads, check the object path prefix')
    # Unexercised DSOs legitimately have no gcda files. The reverse case
    # (collected counters without a matching compilation) signals path drift.
    missed = entries.keys() - opened
    if missed:
        raise ValueError(f'{len(missed)} unread GCC profiles, check object paths: {min(missed)}')
    print(f'GCC feedback: {len(entries)} counter files read', flush=True)


def options(output, view, tools, backend, counters_dir=None):
    """Compute driver arguments for both SDK C and GCC cross compilers.

    Relative gcda names must match even if a second build uses a new work
    directory. Profile application runs in the ordinary compiler, with GCC's
    coverage-mismatch errors intact and unvisited functions still optimized.
    """
    common = ['-fprofile-prefix-path=' + str(output)]
    if counters_dir:
        # Threads can update value histograms independently from the arc
        # counters, even with atomic increments. Smooth sampling skew but
        # keep structural, source location and control-flow mismatches fatal.
        return dict(flags=[*common, '-fprofile-use=' + str(counters_dir), '-fprofile-correction',
                           '-fprofile-partial-training', '-Werror=coverage-mismatch',
                           '-Wno-error=missing-profile'], link=[])

    cross = tools.get('CROSS_CC', {}).get('path')
    if not cross:
        raise ValueError('target libgcov is required for training, set TUNIX_CROSS_CC')
    helper = view / 'pgo_output.o'
    subprocess.run([cross, '--sysroot=' + str(view / 'sysroot'), '-O2', '-fPIC', '-fno-lto',
                    '-c', ROOT / 'tools/pgo_output.c', '-o', helper], check=True)
    archive = Path(subprocess.check_output([cross, '-print-file-name=libgcov.a'],
                                           text=True).strip())
    if not archive.is_absolute() or not archive.is_file():
        raise ValueError('missing Tunix libgcov.a')
    if backend == 'sdk':
        def version(compiler):
            return subprocess.check_output([compiler, '-dumpfullversion'], text=True).strip()
        if version(tools['cc']['path']) != version(cross):
            raise ValueError('SDK and target libgcov compiler versions differ')
    # The SDK uses -nostdlib. Never let the host linker supply Linux libgcov.
    return dict(flags=[*common, '-fprofile-generate=' + GUEST + '/%p', '-fprofile-update=atomic'],
                link=[str(helper), '-Wl,--wrap=fopen', *([str(archive)] if backend == 'sdk' else [])])
