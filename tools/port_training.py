# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Explicit training and promotion. Never entered by ordinary source builds."""

import json
import os
from pathlib import Path
import shutil
import subprocess
import tempfile

import feedback
import pgo_guest
import tpkg
import tpkg_index


def fixture(recipe):
    """Graphic tests use an existing seat fixture, never grant a new user a seat."""
    path = feedback.workload(recipe) / 'guest.json'
    data = json.loads(path.read_bytes()) if path.exists() else {}
    if (not isinstance(data, dict) or data.keys() - {'ports', 'egl', 'archive'}
            or not isinstance(data.get('egl', False), bool)
            or not isinstance(data.get('ports', []), list)
            or not all(isinstance(port, str) and tpkg.TOKEN.fullmatch(port)
                       for port in data.get('ports', []))
            or ('archive' in data and (not isinstance(data['archive'], str)
                                       or not tpkg.TOKEN.fullmatch(data['archive'])
                                       or not data['archive'].endswith('.a')))):
        raise ValueError('invalid training fixture: ' + str(path))
    return data


def link_client(sdk, view, output, root, recipe):
    """Exercise a static library even when the upstream CLI compiles its own copy."""
    info = fixture(recipe)
    if 'archive' not in info:
        return
    tool = 'bin/x86_64-unknown-tunix-cc'
    client = output / 'training-client.o'
    library = root / 'usr/lib' / info['archive']
    # Do not instrument the training harness. Its counters would have no
    # corresponding source during the feedback build.
    subprocess.run([sdk / tool, '-O2', '-fno-lto', '-I' + str(root / 'usr/include'), '-c',
                    feedback.workload(recipe) / 'client.c', '-o', client], check=True)
    subprocess.run([view / tool, client, library, '-o', root / 'usr/bin/training-client'],
                   cwd=output, check=True, close_fds=False)


def check_publication(cache, record):
    """Require the exact archived trial and every split output before activation."""
    outputs = record.get('outputs', {})
    for name, key in [(record['name'], record['build_key']), *outputs.items()]:
        entry = cache.lookup('build', key) if cache else None
        if not entry or not entry[1].is_file() or tpkg.file_hash(entry[1]) != entry[0]:
            raise ValueError('missing or damaged trial package: ' + name)
        metadata = tpkg_index.archive_manifest(entry[1])
        if name == record['name']:
            if metadata != record:
                raise ValueError('workspace differs from trial archive: ' + name)
        elif (metadata['name'] != name or metadata['build_key'] != key
              or metadata['optimization'] != record['optimization']
              or key != tpkg.key(dict(parent=record['build_key'], output=name,
                                     files=metadata['files']))):
            raise ValueError('inconsistent trial output: ' + name)


def training_tools(compiler):
    """Use the coverage format of the target compiler, including on cross hosts."""
    if not compiler:
        raise ValueError('training requires TUNIX_CROSS_CC and its runtime')
    version = subprocess.check_output([compiler, '-dumpfullversion'], text=True).strip()
    tool = Path(compiler.removesuffix('gcc') + 'gcov-tool')
    if not tool.is_file():
        tool = Path(shutil.which('gcov-tool') or 'gcov-tool')
    actual = subprocess.check_output([tool, '--version'], text=True).splitlines()[0]
    if version not in actual.split():
        raise ValueError('training needs a matching gcov-tool for ' + version)
    return tool


def workflow(ports, sdk, action, names):
    """Operate on one source producer and the same resolved dependency graph."""
    if len(names) != 1:
        raise ValueError('select one training port')
    name = ports.training_source(names[0])
    recipe, _ = ports.recipe(name)
    if (recipe.get('build_system') == 'firefox' and
            ports.features.get((name, 'clang'), recipe['features']['clang']['default'])):
        raise ValueError('GCC feedback requires PORTS_FEATURES=firefox-esr.clang=off')
    if '-flto' not in sdk['profile']['flags']:
        raise ValueError('training requires a declared workload and a production SDK')
    store = ports.profiles
    if action in ('train', 'unpin'):
        # Preserve the ordinary selection of every dependency. Only this
        # producer must be unprofiled during the generate pass.
        store.training = name
    else:
        store.enabled = True
        store.trials.add(name)
    request = ports.resolver.request(name)
    if action == 'unpin':
        store.unpin(request.selection, recipe)
        print('Cleared the active profile for ' + name)
        return
    if action == 'sample':
        # A candidate has a different selection key. Other builds keep using
        # the approved package until an explicit promotion.
        for item in ports.runtime:
            ports.resolver.ensure(item)
        ports.assemble(ports.runtime, [name])
        return

    records, build = ports.resolver.dependencies(request)
    if action == 'promote':
        pin = request.selection['optimization']['pgo']
        item = ports.resolver.local(name)
        if not item or item.manifest.get('optimization', {}).get('pgo') != pin:
            raise ValueError('build and test this candidate with port-sample before promotion')
        check_publication(ports.cache, item.manifest)
        store.promote(name, pin, sdk, build)
        print(f"Selected feedback for {name}: {pin['digest']}")
        return

    if store.work != ports.build / 'feedback':
        raise ValueError('generate profiles in their own build directory without TPKG_PROFILE_DIR')
    identity = feedback.identity(request.selection, recipe)
    gcov = training_tools(build.tool_inputs['CROSS_CC']['path'])
    config = fixture(recipe)
    runtime = ports.plan([name, *config.get('ports', [])], runtime_only=True)
    ports.resolver.wanted.update(runtime)
    work = store.work
    work.mkdir(parents=True, exist_ok=True)
    instrument = work / (name + '.instrumented')
    stamp = instrument / 'build.json'
    # Retain this private image only on an interrupted training run. Replaying
    # the guest workload must not require rebuilding a whole browser.
    receipt = dict(build=build.key, workload=identity, gcov=tpkg.file_hash(gcov),
                   collector=tpkg.file_hash(Path(__file__).with_name('pgo_output.c')))
    if not stamp.exists() or json.loads(stamp.read_bytes()) != receipt:
        if instrument.exists():
            shutil.rmtree(instrument)
        instrument.mkdir()
        ports.build_port(request, build, sdk, records, {}, instrument=instrument / 'root')
        stamp.write_bytes(tpkg.json_bytes(receipt))
    with tempfile.TemporaryDirectory(dir=work) as tmp:
        from ports import merge
        temporary = Path(tmp)
        overlay = temporary / 'overlay'
        overlay.mkdir()
        merge(instrument / 'root', overlay, skip_info_index=True)
        for dep in runtime:
            if ports.resolver.request(dep).name == name:
                continue
            ports.resolver.ensure(dep)
            merge(ports.build / 'packages' / dep / 'root', overlay,
                  skip_info_index=True, expected_files=ports.resolver.choices[dep].manifest['files'])
        training = feedback.workload(recipe)
        script = (training / 'run.sh').read_text()
        candidate = temporary / 'candidate'
        candidate.mkdir()
        vm = Path(os.environ.get('TPKG_TRAIN_VM', ports.build / 'training-vm'))
        pgo_guest.run(vm, overlay, script, work / (name + '.logs'), profiles=candidate / 'counters',
                      egl=config.get('egl', False), gcov=gcov,
                      vendor=os.environ.get('IOMMU_TEST_VENDOR', 'intel'))
        record = store.record(identity, sdk, build, candidate / 'counters')
        record.update(collector=receipt['collector'], gcov=receipt['gcov'])
        (candidate / 'profile.json').write_bytes(tpkg.json_bytes(record))
        destination = store.candidate(name)
        previous = temporary / 'previous'
        if destination.exists():
            destination.rename(previous)
        try:
            candidate.rename(destination)
        except OSError:
            if previous.exists():
                previous.rename(destination)
            raise
        print('Collected training profile for ' + name + ': ' + tpkg.key(record))
    if os.environ.get('TPKG_KEEP_WORK') != '1':
        shutil.rmtree(instrument)
