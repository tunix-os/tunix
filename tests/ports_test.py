#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Exercise real source preparation, dependency caches and package ownership."""
import hashlib
import gzip
import io
import json
import os
import shutil
from pathlib import Path
import sys
import subprocess
import tarfile
import tempfile
from unittest import mock
import zipfile
import sqlite3

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tools'))
from ports import Ports, audit_payload, inventory, merge, generate_info_index
import port_inputs
import port_notices
import qt_host
import recovery_manifest
import rust_products
import tpkg
import tpkg_image
import tpkg_workflow


def rejected(operation, exception=ValueError):
    try:
        operation()
    except exception:
        return
    raise AssertionError('invalid input accepted')


def check_native_manuals():
    pages = {p.name for p in (ROOT / 'userspace/man').glob('*.[1-9]')}
    recipe = json.loads((ROOT / 'ports/tunix-manpages/package.json').read_text())
    installed = {entry['from']: entry['to'] for entry in recipe['install_files']}
    assert installed == {name: f'usr/share/man/man{name[-1]}/{name}' for name in pages}

    # The keytest inventory excludes the upstream shells and BusyBox applets.
    # PID 1, its child test helper and the service roles have no user CLI.
    commands = {Path(path).name for path in recovery_manifest.entries('keytest')
                if Path(path).parent.name in ('bin', 'sbin') and not path.endswith('-srv')}
    commands -= {'init', 'child'}
    documented = {Path(name).stem for name in pages if name.endswith(('.1', '.8'))}
    assert not commands - documented, f'missing command manuals: {sorted(commands - documented)}'


check_native_manuals()


def check_rust_ports(base):
    # A fresh checkout can list and plan the whole Rust catalog without
    # LLVM, Cargo, saved products, or even a generated C SDK.
    catalog = Ports(base / 'rust-catalog')
    assert set(rust_products.SPLITS) <= set(catalog.names())
    for name in ('ripgrep', 'elfx86exts'):
        assert catalog.plan([name], runtime_only=True) == ['libgcc-s1', name]
    # The Make target supplies the same roots it uses for both image types.
    if sys.argv[1:]:
        assert set(rust_products.SPLITS) <= set(sys.argv[1:])


def check_web_ports(base):
    """Binary consumers need the producer identity, never a bootstrapped compiler."""
    production = dict(target='x86_64-unknown-tunix', profile=dict(flags=['-flto']))
    development = dict(production, profile=dict(flags=[]))
    area = base / 'web-catalog'
    with mock.patch.dict(os.environ, PATH=''):
        catalog = Ports(area)
        assert 'libnghttp2-14' in catalog.plan(['curl'], runtime_only=True)
        assert 'libnghttp2-dev' in catalog.plan(['libcurl4-openssl-dev'], runtime_only=True)
        assert {'fonts-noto-cjk', 'fonts-jetbrains-mono'} <= set(
            catalog.plan(['fonts'], runtime_only=True))
        compiler = catalog.request('llvm', production).selection['llvm']['compiler']
        # The default browser must never see an existing GCC feedback pin.
        with mock.patch.object(catalog.profiles, 'pin', side_effect=AssertionError):
            browser = catalog.request('firefox-esr', production).selection
        assert browser['clang'] == compiler
        policy = browser['optimization']
        assert policy['compiler'] == 'clang' and policy['lto'] == 'thin' and policy['cfi']
        assert 'pgo' not in policy
        debug = catalog.request('firefox-esr', development).selection
        assert not debug['features']['cfi'] and debug['optimization']['lto'] == 'off'

        def variant(*choices, sdk=production):
            ports = Ports(area, features=['firefox-esr.' + option for option in choices])
            return ports.request('firefox-esr', sdk, allow_feedback=False).selection

        unchecked = variant('cfi=off')
        assert not unchecked['optimization']['cfi'] and unchecked['optimization']['lto'] == 'thin'
        gnu = variant('clang=off')
        assert 'clang' not in gnu and not gnu['features']['cfi']
        assert gnu['optimization']['lto'] == 'full'
        rejected(lambda: variant('clang=off', 'cfi=on'))
        rejected(lambda: variant('cfi=on', sdk=development))


def check_supertuxkart(base):
    """A binary install needs game content and decoders, even without a build tree."""
    catalog = Ports(base / 'kart-catalog')
    runtime = set(catalog.plan(['supertuxkart'], runtime_only=True))
    assert {'supertuxkart-data', 'libsdl2-2.0-0', 'libgl1', 'libvorbisfile3',
            'libvorbis0a', 'libogg0', 'libsamplerate0'} <= runtime
    assert not any(name.endswith('-dev') for name in runtime)
    assert 'libvorbisenc2' not in runtime

    # The main notice is installed separately. Identical credits in two
    # directories still apply to different assets and need both paths.
    assets = base / 'kart-assets'
    notices = ('music/licenses.txt', 'tracks/a/License.txt',
               'tracks/b/licence2.txt', 'tracks/c/Music_license.rtf')
    for relative in notices:
        path = assets / relative
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text('Shared credits', encoding='utf-8-sig')
    (assets / 'licenses.txt').write_text('Top level')
    (assets / 'tracks/a/license_plate.png').write_bytes(b'\0')
    credits = base / 'kart-credits'
    subprocess.run([sys.executable, ROOT / 'ports/supertuxkart-data/notices.py',
                    assets, credits], check=True)
    assert credits.read_text() == ''.join(
        f'--- {name} ---\nShared credits\n\n' for name in notices)


def check_libc_member_order(base):
    """Demo and prebuilt SDKs must link libc in the same order across locales."""
    probe = base / 'libc-order.mk'
    probe.write_text("""include Makefile
libc-order:
	@printf '%s\\n' $(USER_COMMON)
""")
    clean = {k: v for k, v in os.environ.items()
             if k not in ('MAKEFLAGS', 'MAKEOVERRIDES', 'MFLAGS')}

    def objects(locale):
        return subprocess.check_output(
            ['make', '-j32', '--no-print-directory', '-f', probe, 'libc-order',
             f'BUILD_DIR={base}/libc-order'], cwd=ROOT, env=dict(clean, LC_ALL=locale),
            text=True).splitlines()

    expected = objects('C')
    assert any('/musl/math/' in path for path in expected)
    assert objects('en_US.UTF-8') == expected, 'host collation changed the static SDK runtime'


def check_firefox_tools(ports, base):
    """A demo cache miss must find the same private tools as make firefox."""
    # Exercise the real Make defaults with the workspace change made by demo.
    # Drop the invoking make's exports so they cannot mask a missing export.
    probe = base / 'host.mk'
    probe.write_text("""include mk/firefox.mk
outer:
	+@$(MAKE) --no-print-directory -f "$(firstword $(MAKEFILE_LIST))" inner BUILD_DIR="$(BUILD_DIR)/demo"
inner:
	@printf '%s\\n' "$$FIREFOX_HOST"
""")
    clean = {k: v for k, v in os.environ.items()
             if k not in ('FIREFOX_HOST', 'FIREFOX_DIR', 'MAKEFLAGS', 'MAKEOVERRIDES', 'MFLAGS')}
    output = subprocess.check_output(['make', '-j32', '--no-print-directory', '-f', probe,
                                      'outer', f'BUILD_DIR={base}'], cwd=ROOT, env=clean, text=True)
    host = base / 'firefox/host'
    assert output.strip() == str(host)
    name = 'test-tunix-autoconf'
    for directory in ('bin', 'usr/bin'):
        tool = host / directory / name
        tool.parent.mkdir(parents=True)
        tool.write_text('#!/bin/sh\nexit 0\n')
        tool.chmod(0o755)
    sdk = ports.sdk_inputs()
    request = ports.request('a', sdk)
    request.recipe.update(build_system='firefox', host_tools=[name])
    with mock.patch.dict(os.environ, FIREFOX_HOST=str(host)), mock.patch.object(
            rust_products, 'cross_tools', return_value={}):
        for expected in (host / 'bin' / name, host / 'usr/bin' / name):
            env = ports.environment(request.recipe, request.directory, ports.sdk)
            assert shutil.which(name, path=env['PATH']) == str(expected)
            build = ports.exact_build(request, sdk, [])
            assert build.host_tools[name] == dict(path=str(expected), sha256=tpkg.file_hash(expected))
            # The browser's tools cannot shadow system tools for other ports.
            rejected(lambda: ports.environment(dict(host_tools=[name]), request.directory, ports.sdk))
            expected.unlink()
        rejected(lambda: ports.environment(request.recipe, request.directory, ports.sdk))


with tempfile.TemporaryDirectory(prefix='ports-test-', dir=ROOT / 'build') as temporary:
    os.umask(0o022)
    base = Path(temporary)
    check_rust_ports(base)
    check_web_ports(base)
    check_supertuxkart(base)
    check_libc_member_order(base)
    # Only the exact comment prefix can be ignored for compatible reuse.
    # A change to the interpreter, header body or build flags still matters.
    prologue = b'# SPDX-License-Identifier: GPL-2.0-or-later\n# Copyright (c) 2026 Tunix contributors\n\n'
    body = b'#!/bin/sh\n' + prologue + b'make all\n'
    assert port_inputs.before_notice(body) == b'#!/bin/sh\nmake all\n'
    assert port_inputs.before_notice(body.replace(b'all', b'install')) != port_inputs.before_notice(body)
    assert port_inputs.before_notice(b'prefix' + body) == b'prefix' + body

    upstream = base / 'release'
    upstream.mkdir()
    staged = base / 'notice-test'
    staged.mkdir()
    recipe_info = dict(name='utility')
    pin = dict(kind='archive', url='https://example.org/utility.tar.gz')
    rejected(lambda: port_notices.collect(recipe_info, pin, upstream, staged))
    (upstream / 'COPYING').write_text('Original license')
    (upstream / 'NOTICE').write_text('Additional terms')
    text = port_notices.collect(recipe_info, pin, upstream, staged)
    assert 'Original license' in text and 'Additional terms' in text
    (staged / 'usr').symlink_to(upstream)
    rejected(lambda: port_notices.install(staged, 'utility', text))
    assert not (upstream / 'share').exists()

    # CRT objects travel as data files under the development library tree.
    # The same bytes placed on PATH or marked executable must be refused.
    objects = base / 'relocatable'
    crt = objects / 'usr/lib/crt1.o'
    crt.parent.mkdir(parents=True)
    subprocess.run(['gcc', '-x', 'c', '-c', '-o', crt, '-'], input=b'int crt_symbol;', check=True)
    assert audit_payload(objects)
    crt.chmod(0o755)
    rejected(lambda: audit_payload(objects))
    crt.chmod(0o644)
    resource = crt.with_name('qrc_resource.cpp.o')
    crt.rename(resource)
    assert not audit_payload(objects)
    resource.rename(crt)
    misplaced = objects / 'usr/bin/crt1.o'
    misplaced.parent.mkdir()
    crt.rename(misplaced)
    rejected(lambda: audit_payload(objects))
    module = objects / 'usr/lib/grub/x86_64-efi/normal.mod'
    module.parent.mkdir(parents=True)
    misplaced.rename(module)
    rejected(lambda: audit_payload(objects))
    assert not audit_payload(objects, efi_modules=True)
    module.chmod(0o755)
    rejected(lambda: audit_payload(objects, efi_modules=True))
    module.chmod(0o644)
    module.rename(crt)
    crt.write_bytes(crt.read_bytes()[:64])
    rejected(lambda: audit_payload(objects))
    recipes = base / 'recipes'
    sdk = base / 'sdk'
    (sdk / 'sysroot/usr/lib').mkdir(parents=True)
    (sdk / 'sdk.json').write_text(json.dumps(dict(target='x86_64-unknown-tunix')))
    ports = Ports(base / 'output', sdk, recipes)

    # Planning Qt consumers must be offline. A QML generator change invalidates
    # QML builds without perturbing Qt Core, Widgets or their consumers.
    generators = base / 'qt-generators'
    for name in qt_host.MODULES:
        (generators / name).mkdir(parents=True)
        shutil.copyfile(ROOT / 'ports' / name / 'package.json', generators / name / 'package.json')
    core_pin = qt_host.specification(generators, 'qt6-base')
    quick_pin = qt_host.specification(generators, 'qt6-declarative')
    assert 'qt6-declarative' not in core_pin and 'qt6-shadertools' in quick_pin
    manifest = generators / 'qt6-declarative/package.json'
    definition = json.loads(manifest.read_text())
    definition['source']['sha256'] = '0' * 64
    manifest.write_text(json.dumps(definition))
    assert qt_host.specification(generators, 'qt6-base') == core_pin
    assert qt_host.specification(generators, 'qt6-declarative') != quick_pin
    definition['package_version'] += '.1'
    manifest.write_text(json.dumps(definition))
    rejected(lambda: qt_host.specification(generators, 'qt6-declarative'))
    rejected(lambda: qt_host.specification(generators, 'unknown'))

    # lrelease is an opt-in host tool. Editing its patch changes the key for
    # translated CMake projects without invalidating rcc-only icon packages.
    for name in ('papirus-icon-theme', 'hicolor-icon-theme', 'qt6-l10n-tools'):
        shutil.copytree(ROOT / 'ports' / name, generators / name)
    tool_manifest = generators / 'qt6-l10n-tools/package.json'
    translated = generators / 'translated/package.json'
    translated.parent.mkdir()
    definition = json.loads((generators / 'papirus-icon-theme/package.json').read_text())
    resource = generators / 'resource/package.json'
    resource.parent.mkdir()
    definition.update(name='resource', qt_host_tools='qt6-base')
    resource.write_text(json.dumps(definition))
    definition.update(name='translated', build_system='cmake-ninja', qt_linguist=True)
    translated.write_text(json.dumps(definition))

    def planned(port):
        generator_ports = Ports(base / 'offline', sdk, generators)
        return generator_ports.request(port, dict(target='x86_64-unknown-tunix',
                                                  profile=dict(flags=['-flto']))).selection

    icons = planned('papirus-icon-theme')
    translation = planned('translated')
    assert 'qt_linguist' not in icons and 'qt_generators' not in icons
    assert planned('resource')['qt_generators'] == core_pin
    patch = next((generators / 'qt6-l10n-tools/patches').glob('*.patch'))
    patch.write_bytes(patch.read_bytes() + b'\n')
    assert planned('translated')['qt_linguist'] != translation['qt_linguist']
    assert planned('papirus-icon-theme') == icons
    tools = json.loads(tool_manifest.read_text())
    tools['package_version'] += '.1'
    tool_manifest.write_text(json.dumps(tools))
    rejected(lambda: planned('translated'))
    definition.pop('qt_host_tools')
    translated.write_text(json.dumps(definition))
    rejected(lambda: planned('translated'))

    def recipe(name, dependencies=()):
        directory = recipes / name
        directory.mkdir(parents=True, exist_ok=True)
        source = base / ('source-' + name)
        source.mkdir(exist_ok=True)
        (source / 'data').write_text('original\n')
        (source / 'COPYING').write_text('Fixture redistribution notice\n')
        (source / 'Makefile').write_text(
            'all:\n\t@echo built > stamp\n'
            'install:\n\tmkdir -p $(DESTDIR)/usr/share/' + name + '\n'
            '\tcp data $(DESTDIR)/usr/share/' + name + '/data\n')
        value = dict(version=1, name=name, source=dict(kind='local', path=str(source.relative_to(ROOT))),
                     build_system='make', dependencies=list(dependencies))
        (directory / 'package.json').write_text(json.dumps(value))
        return directory, source, value

    # Share repo-private source with a local port without putting it in
    # the SDK. Edits must select a new prepared tree without changing the old.
    extra, _, extra_recipe = recipe('repo-extra')
    header = base / 'private-header'
    header.write_text('private source v1\n')
    extra_recipe['source']['files'] = [
        dict(repo_path=str(header.relative_to(ROOT)), path='shared/private-header'),
    ]
    manifest = extra / 'package.json'
    manifest.write_text(json.dumps(extra_recipe))
    older, old_key = ports.prepare('repo-extra')
    header.write_text('private source v2\n')
    newer, new_key = ports.prepare('repo-extra')
    assert old_key != new_key
    assert (older / 'shared/private-header').read_text() == 'private source v1\n'
    assert (newer / 'shared/private-header').read_text() == 'private source v2\n'
    extra_recipe['source']['files'][0]['path'] = '../outside'
    manifest.write_text(json.dumps(extra_recipe))
    rejected(lambda: ports.prepare('repo-extra'))

    a, source_a, value_a = recipe('a')
    b, source_b, value_b = recipe('b', ['a'])
    value_b['install_files'] = [dict(**{'from': 'data'}, to='usr/share/b/data')]
    (b / 'generated').write_text('host generated data\n')
    value_b['install_commands'] = [['cp', '{recipe}/generated', '{destdir}/usr/share/b/generated']]
    # Recipe-local arguments must survive recursive Make without inheriting
    # Tunix's own command-line variables into an unrelated upstream project.
    (source_b / 'Makefile').write_text(
        'all:\n\t$(MAKE) -f child.mk\n'
        'install:\n\tmkdir -p $(DESTDIR)/usr/share/b\n\tcp data $(DESTDIR)/usr/share/b/data\n')
    (source_b / 'child.mk').write_text('PROFILE=wrong\nall:\n\ttest "$(PROFILE)" = native\n')
    value_b['make_args'] = ['PROFILE=native']
    (b / 'package.json').write_text(json.dumps(value_b))
    assert ports.plan(['b', 'a']) == ['a', 'b']
    assert ports.plan([]) == []
    rejected(lambda: ports.recipe('../escape'))
    value_a['dependencies'] = ['b']
    (a / 'package.json').write_text(json.dumps(value_a))
    rejected(lambda: ports.plan(['b']))
    value_a['dependencies'] = []
    (a / 'package.json').write_text(json.dumps(value_a))
    patches = a / 'patches'
    patches.mkdir()
    (patches / 'series').write_text('0001-data.patch\n')
    (patches / '0001-data.patch').write_text('--- a/data\n+++ b/data\n@@ -1 +1 @@\n-original\n+patched\n')
    prepared, key = ports.prepare('a')
    assert (prepared / 'data').read_text() == 'patched\n'
    assert (source_a / 'data').read_text() == 'original\n'
    assert ports.prepare('a') == (prepared, key)
    (prepared / 'data').write_text('unexported developer edit\n')
    rejected(lambda: ports.prepare('a'))
    assert (prepared / 'data').read_text() == 'unexported developer edit\n'
    (prepared / 'data').write_text('patched\n')
    os.umask(0o002) # The child build/install policy is independent of this mask.
    ports.execute('stage', ['b'])
    os.umask(0o022)
    assert inventory(ports.build / 'packages/a/root')['usr']['mode'] == 0o755
    assert (ports.build / 'ports-root/usr/share/a/data').read_text() == 'patched\n'
    assert (ports.build / 'ports-root/usr/share/b/generated').read_text() == 'host generated data\n'
    assert ports.environment(value_b, b, sdk)['TUNIX_SYSROOT'] == str(sdk / 'sysroot')
    check_firefox_tools(ports, base)
    manifest = ports.build / 'packages/b/manifest.json'
    previous = manifest.read_bytes()
    timestamp = manifest.stat().st_mtime_ns
    ports.execute('stage', ['b'])
    assert manifest.read_bytes() == previous and manifest.stat().st_mtime_ns == timestamp
    assert not (sdk / 'sysroot/usr/share').exists(), 'base SDK was mutated by dependencies'
    assert (ports.work / 'sdk/b/sysroot/usr/share/a/data').exists()
    (source_b / 'data').write_text('changed\n')
    ports.execute('stage', ['b'])
    assert manifest.read_bytes() != previous
    assert (ports.build / 'ports-root/usr/share/b/data').read_text() == 'changed\n'
    # Reassembly drops removed selections, rather than retaining stale packages.
    ports.execute('stage', ['a'])
    assert not (ports.build / 'ports-root/usr/share/b').exists()

    # A real archive is shared across independent build workspaces. Split
    # build requirements feed the compiler but stay out of the installed tree.
    binary, source_binary, value = recipe('binary')
    value.pop('dependencies')
    value.update(package_version='1.2', package_revision=3, build_dependencies=['a'],
                 runtime_dependencies=[])
    (binary / 'package.json').write_text(json.dumps(value))
    (source_binary / 'Makefile').write_text(
        (source_binary / 'Makefile').read_text()
        + '\tln $(DESTDIR)/usr/share/binary/data $(DESTDIR)/usr/share/binary/linked\n'
          '\tln -s /usr/share/binary/data $(DESTDIR)/usr/share/binary/symlink\n')
    sdk_meta = sdk / 'sdk.json'
    sdk_value = json.loads(sdk_meta.read_text())
    sdk_value['tpkg_target'] = json.loads((ROOT / 'tools/tpkg-target.json').read_text())
    sdk_meta.write_text(json.dumps(sdk_value))

    # user-srv links a port before the disk staging rule runs. An empty
    # private cache must stop that Make rule as well, without fetching source.
    crypt = base / 'embedded'
    result = subprocess.run(['make', '-o', 'sdk', str(crypt / 'packages/libcrypt-dev/root/usr/lib/libcrypt.a'),
                             'TPKG_BINARY_ONLY=1', 'BUILD_DIR=' + str(crypt), 'SDK_DIR=' + str(sdk),
                             'TPKG_CACHE_DIR=' + str(crypt / 'empty-cache')],
                            cwd=ROOT, capture_output=True, text=True, close_fds=False)
    assert result.returncode and 'no compatible binary package for libcrypt-dev' in result.stderr, result
    assert not (crypt / 'ports/sources').exists()

    cache = base / 'tpkg'
    producer = Ports(base / 'producer', sdk, recipes, cache=cache)
    with mock.patch.dict(os.environ, TPKG_KEEP_WORK='1'):
        producer.execute('build', ['a'])
    assert (producer.work / 'sdk/a').is_dir()
    with mock.patch.dict(os.environ, TPKG_KEEP_WORK='0'):
        producer.execute('build', ['binary'])
    assert not (producer.work / 'sdk/binary').exists()
    assert not list((producer.work / 'build').glob('binary-*'))
    receipt = json.loads((producer.build / 'packages/binary/manifest.json').read_text())
    assert receipt['package_version'] == '1.2' and receipt['package_revision'] == 3
    assert receipt['build_dependencies'] == ['a'] and not receipt['runtime_dependencies']

    consumer = Ports(base / 'consumer', sdk, recipes, cache=cache)
    consumer.execute('stage', ['binary'], binary_only=True, exact=True)
    assert not (consumer.work / 'sources').exists()
    path = consumer.build / 'ports-root/usr/share/binary'
    assert (path / 'data').stat().st_ino == (path / 'linked').stat().st_ino
    assert os.readlink(path / 'symlink') == '/usr/share/binary/data'
    assert not (consumer.build / 'ports-root/usr/share/a').exists()

    # A changed SDK or test harness changes neither the reviewed target ABI
    # nor the package request. Exact builds still reject the old artifact.
    value['guest_test'] = ['true']
    (binary / 'package.json').write_text(json.dumps(value))
    (sdk / 'sysroot/usr/lib/implementation-only').write_text('new SDK artifact')
    compatible = Ports(base / 'compatible', sdk, recipes, cache=cache)
    rejected(lambda: compatible.execute('stage', ['binary'], binary_only=True, exact=True))
    compatible.execute('stage', ['binary'], binary_only=True)
    assert not (compatible.work / 'sources').exists()
    assert json.loads((compatible.build / 'packages/binary/manifest.json').read_text()) == receipt

    # Recovery executables keep the SDK baked into their static image. Only an
    # explicitly selected standalone variant may reuse it across SDK changes.
    checker, checker_source, checker_recipe = recipe('checker')
    checker_recipe.update(standalone_static_feature='recovery',
                          features={'recovery': {'default': False}})
    (checker / 'package.json').write_text(json.dumps(checker_recipe))
    (checker_source / 'start.c').write_text('void _start(void) { for (;;) {} }\n')
    (checker_source / 'Makefile').write_text(
        'all:\n\tgcc -nostdlib -static-pie -Wl,-z,shstk -o checker start.c\n'
        'install:\n\tinstall -Dm755 checker $(DESTDIR)/usr/sbin/checker\n')
    feature = ['checker.recovery=on']
    recovery = Ports(base / 'recovery', sdk, recipes, cache=cache, features=feature)
    recovery.execute('resolve', ['checker'])
    receipt_path = 'packages/checker/manifest.json'
    recovery_receipt = json.loads((recovery.build / receipt_path).read_text())
    assert recovery_receipt['standalone_static'] and recovery_receipt['static_runtime']
    producer.execute('resolve', ['checker'])
    archive_input = sdk / 'sysroot/usr/lib/libc.a'
    archive_input.write_bytes(b'changed SDK implementation')
    new_recovery = Ports(base / 'new-recovery', sdk, recipes, cache=cache, features=feature)
    rejected(lambda: new_recovery.execute('resolve', ['checker'], binary_only=True, exact=True))
    new_recovery.execute('resolve', ['checker'], binary_only=True)
    assert not (new_recovery.work / 'sources').exists()
    assert json.loads((new_recovery.build / receipt_path).read_text()) == recovery_receipt
    rejected(lambda: consumer.execute('resolve', ['checker'], binary_only=True))
    archive_input.unlink()

    # A changed reviewed ABI must refuse both references in a fresh consumer.
    sdk_value['tpkg_target']['kernel_abi'] += 1
    sdk_meta.write_text(json.dumps(sdk_value))
    mismatch = Ports(base / 'mismatch', sdk, recipes, cache=cache)
    rejected(lambda: mismatch.execute('stage', ['binary'], binary_only=True))
    recovery_mismatch = Ports(base / 'recovery-mismatch', sdk, recipes, cache=cache, features=feature)
    rejected(lambda: recovery_mismatch.execute('resolve', ['checker'], binary_only=True))
    sdk_value['tpkg_target']['kernel_abi'] -= 1
    sdk_meta.write_text(json.dumps(sdk_value))

    checksum, archive = producer.cache.lookup('build', receipt['build_key'])
    archive.write_bytes(b'damaged blob')
    corrupt = Ports(base / 'corrupt', sdk, recipes, cache=cache)
    rejected(lambda: corrupt.execute('stage', ['binary'], binary_only=True))
    assert not (corrupt.build / 'ports-root').exists()
    assert not (corrupt.build / 'packages/binary').exists()
    # A source build replaces the damaged content-addressed object and the
    # subsequent consumer uses the newly verified artifact.
    corrupt.execute('build', ['binary'])
    restored = Ports(base / 'restored', sdk, recipes, cache=cache)
    restored.execute('stage', ['binary'], binary_only=True)
    assert (restored.build / 'ports-root/usr/share/binary/data').read_text() == 'original\n'

    # Source-layout configure must run only in a private writable build copy.
    d, source_d, value_d = recipe('d')
    value_d['build_system'] = 'configure-in-tree'
    (source_d / 'configure').write_text('#!/bin/sh\ntest -f data || exit 1\necho configured > generated\n')
    (source_d / 'configure').chmod(0o755)
    (d / 'package.json').write_text(json.dumps(value_d))
    ports.execute('build', ['d'])
    prepared_d, _ = ports.prepare('d')
    assert not (prepared_d / 'generated').exists()
    assert not (source_d / 'generated').exists()
    assert list((ports.work / 'build').glob('d-*/generated'))

    # Small configure scripts (ed) ignore environment assignments. Pass the
    # SDK compiler explicitly without Autoconf's unsupported triplet options.
    simple, simple_source, simple_value = recipe('simple')
    simple_value['build_system'] = 'configure-simple'
    (simple_source / 'configure').write_text(
        '#!/bin/sh\n'
        'for arg do case "$arg" in --host=*|--build=*) exit 1;; esac; done\n'
        'printf "%s\\n" "$@" > configured\n'
        'cp "$(dirname "$0")/Makefile" "$(dirname "$0")/data" .\n')
    (simple_source / 'configure').chmod(0o755)
    (simple / 'package.json').write_text(json.dumps(simple_value))
    ports.execute('build', ['simple'])
    configured = next((ports.work / 'build').glob('simple-*/configured')).read_text()
    assert 'CC=x86_64-unknown-tunix-gcc' in configured
    assert '--prefix=/usr' in configured

    # OpenSSL uses Perl Configure and install_sw, not Autoconf/install.
    e, source_e, value_e = recipe('e')
    value_e.update(build_system='openssl', configure_args=['tunix-test'],
                   install_target='install_sw')
    (source_e / 'Makefile').write_text((source_e / 'Makefile').read_text().replace('install:', 'install_sw:'))
    (source_e / 'Configure').write_text(
        'die "wrong target" unless grep { $_ eq "tunix-test" } @ARGV;\n'
        'die "autoconf arguments" if grep { /^--host=/ } @ARGV;\n'
        'open(my $out, ">", "configured") or die $!; print $out "native";\n')
    (e / 'package.json').write_text(json.dumps(value_e))
    ports.execute('build', ['e'])
    assert (ports.build / 'packages/e/root/usr/share/e/data').read_text() == 'original\n'
    prepared_e, _ = ports.prepare('e')
    assert not (prepared_e / 'configured').exists()
    assert list((ports.work / 'build').glob('e-*/configured'))

    payload = base / 'payload'
    (payload / 'usr/bin').mkdir(parents=True)
    file = payload / 'usr/bin/one'
    file.write_text('content')
    os.link(file, payload / 'usr/bin/two')
    (payload / 'usr/bin/link').symlink_to('/usr/bin/one')
    assert inventory(payload)['usr/bin/two']['hardlink'] == 'usr/bin/one'
    destination = base / 'destination'
    destination.mkdir()
    merge(payload, destination)
    assert (destination / 'usr/bin/one').stat().st_ino == (destination / 'usr/bin/two').stat().st_ino
    assert os.readlink(destination / 'usr/bin/link') == '/usr/bin/one'
    file.write_text('collision')
    rejected(lambda: merge(payload, destination))
    # A target symlink cannot redirect host installation outside staging.
    destination2 = base / 'destination2'
    destination2.mkdir()
    (destination2 / 'usr').symlink_to(base / 'elsewhere')
    rejected(lambda: merge(payload, destination2))

    # Per-package Info menus differ legitimately. Assemble manual payloads,
    # regenerate their shared menu, and retain strict conflicts elsewhere.
    info_root = base / 'info-root'
    info_root.mkdir()
    ownership = {}
    for name in ('alpha', 'beta'):
        package = base / ('info-' + name)
        info = package / 'usr/share/info'
        info.mkdir(parents=True)
        (info / 'dir').write_text('package-local menu for ' + name)
        (info / (name + '.info')).write_text(
            'INFO-DIR-SECTION Tunix tests\nSTART-INFO-DIR-ENTRY\n'
            f'* {name}: ({name}). Test manual.\nEND-INFO-DIR-ENTRY\n'
            f'\x1f\nFile: {name}.info, Node: Top\nTest manual.\n')
        merge(package, info_root, ownership, name, skip_info_index=True)
    compressed = info_root / 'usr/share/info/gamma.info.gz'
    compressed.write_bytes(gzip.compress(
        b'INFO-DIR-SECTION Tunix tests\nSTART-INFO-DIR-ENTRY\n'
        b'* gamma: (gamma). Compressed manual.\nEND-INFO-DIR-ENTRY\n'
        b'\x1f\nFile: gamma.info, Node: Top\nCompressed manual.\n', mtime=0))
    (info_root / 'usr/share/info/gamma.info-1').write_text('split continuation without a header')
    (info_root / 'usr/share/info/link.info').symlink_to('/nonexistent/target-side-manual')
    assert not (info_root / 'usr/share/info/dir').exists()
    generate_info_index(info_root, ownership)
    menu = (info_root / 'usr/share/info/dir').read_bytes()
    assert b'* alpha: (alpha).' in menu and b'* beta: (beta).' in menu and b'* gamma: (gamma).' in menu
    assert b'package-local' not in menu
    assert ownership['usr/share/info/dir'] == ['@generated:install-info']
    assert (info_root / 'usr/share/info/dir').stat().st_mode & 0o777 == 0o644
    # Root-image merging copies the already-assembled menu normally.
    copy = base / 'info-copy'
    copy.mkdir()
    merge(info_root, copy)
    assert (copy / 'usr/share/info/dir').read_bytes() == menu
    # Neither an existing index nor a symlink supplied as a package menu can
    # redirect the host tool or silently disable normal collision checks.
    rejected(lambda: generate_info_index(info_root, ownership))
    bad = base / 'info-bad/usr/share/info'
    bad.mkdir(parents=True)
    (bad / 'dir').symlink_to('/tmp/foreign-info-index')
    rejected(lambda: merge(base / 'info-bad', info_root, skip_info_index=True))

    redirected = base / 'info-redirected'
    redirected.mkdir()
    (redirected / 'usr').symlink_to(info_root / 'usr')
    rejected(lambda: generate_info_index(redirected, {}))

    for name, dependencies in (('infoalpha', ()), ('infobeta', ('infoalpha',))):
        location, source, value = recipe(name, dependencies)
        (source / 'manual.info').write_text(
            'INFO-DIR-SECTION Integration\nSTART-INFO-DIR-ENTRY\n'
            f'* {name}: ({name}). Integration manual.\nEND-INFO-DIR-ENTRY\n'
            f'\x1f\nFile: {name}.info, Node: Top\nIntegration manual.\n')
        (source / 'dir').write_text('generated per-package menu: ' + name)
        value['install_files'] = [
            dict(**{'from': 'manual.info'}, to=f'usr/share/info/{name}.info'),
            dict(**{'from': 'dir'}, to='usr/share/info/dir')]
        (location / 'package.json').write_text(json.dumps(value))
    ports.execute('stage', ['infobeta'])
    index = ports.build / 'ports-root/usr/share/info/dir'
    assert b'* infoalpha:' in index.read_bytes() and b'* infobeta:' in index.read_bytes()
    owner_map = json.loads((ports.build / 'ports-ownership.json').read_text())
    assert owner_map['usr/share/info/dir'] == ['@generated:install-info']
    # Replacing a selection regenerates the index without stale menu entries.
    ports.execute('stage', ['infoalpha'])
    assert b'* infoalpha:' in index.read_bytes() and b'* infobeta:' not in index.read_bytes()

    archive = base / 'source.tar.gz'
    with tarfile.open(archive, 'w:gz') as data:
        data.add(source_b, arcname='release')
    c, _, value_c = recipe('c')
    value_c['source'] = dict(kind='archive', url=archive.as_uri(),
                            sha256=hashlib.sha256(archive.read_bytes()).hexdigest())
    (c / 'package.json').write_text(json.dumps(value_c))
    tree, _ = ports.prepare('c')
    assert (tree / 'data').read_text() == 'changed\n'
    zipped = base / 'source.zip'
    z, _, value_z = recipe('zipped')
    for member in ('release/data', '../outside', '/absolute'):
        with zipfile.ZipFile(zipped, 'w') as data:
            data.writestr(member, 'release fixture\n')
        value_z['source'] = dict(kind='archive', url=zipped.as_uri(),
                                 sha256=hashlib.sha256(zipped.read_bytes()).hexdigest())
        (z / 'package.json').write_text(json.dumps(value_z))
        if member == 'release/data':
            tree_z, _ = ports.prepare('zipped')
            assert (tree_z / 'data').read_text() == 'release fixture\n'
        else:
            rejected(lambda: ports.prepare('zipped'))
    # External weights land in the prepared tree only after checksum validation.
    asset = base / 'weights.bin'
    asset.write_bytes(b'pinned weights')
    entry = dict(path='weights.bin', url=asset.as_uri(),
                 sha256=hashlib.sha256(asset.read_bytes()).hexdigest())
    value_c['source']['files'] = [entry]
    (c / 'package.json').write_text(json.dumps(value_c))
    prepared, _ = ports.prepare('c')
    assert prepared != tree and (prepared / 'weights.bin').read_bytes() == b'pinned weights'
    assert (tree / 'data').read_text() == 'changed\n'
    for destination in ('../outside', 'data'):
        entry['path'] = destination
        (c / 'package.json').write_text(json.dumps(value_c))
        rejected(lambda: ports.prepare('c'))
    entry.update(path='weights.bin', sha256='0' * 64)
    (c / 'package.json').write_text(json.dumps(value_c))
    rejected(lambda: ports.prepare('c'))
    del value_c['source']['files']
    (c / 'package.json').write_text(json.dumps(value_c))
    # Lzip releases use the same checksum and safe extraction policy.
    compressed_lzip = base / 'source.tar.lz'
    raw_tar = base / 'source.tar'
    with tarfile.open(raw_tar, 'w') as data:
        data.add(source_b, arcname='release')
    with compressed_lzip.open('wb') as output:
        subprocess.run(['lzip', '-c', str(raw_tar)], stdout=output, check=True)
    lz, _, value_lz = recipe('lzip')
    value_lz['source'] = dict(kind='archive', url=compressed_lzip.as_uri(),
                             sha256=hashlib.sha256(compressed_lzip.read_bytes()).hexdigest())
    (lz / 'package.json').write_text(json.dumps(value_lz))
    lz_tree, _ = ports.prepare('lzip')
    assert (lz_tree / 'data').read_text() == 'changed\n'
    # Corrupted cache contents cannot silently become a different source tree.
    cached = ports.build / 'distfiles' / (value_c['source']['sha256'] + '.tar')
    cached.write_bytes(b'wrong archive')
    rejected(lambda: ports.prepare('c'))
    with tarfile.open(archive, 'w') as data:
        member = tarfile.TarInfo('../outside')
        member.size = 1
        data.addfile(member, io.BytesIO(b'x'))
    value_c['source']['sha256'] = hashlib.sha256(archive.read_bytes()).hexdigest()
    (c / 'package.json').write_text(json.dumps(value_c))
    rejected(lambda: ports.prepare('c'), tarfile.TarError)
    assert not (base / 'outside').exists()

    # Build one feature profile, lock the exact archive and replay it in a
    # separate workspace without its recipes or source tree.
    feature, feature_source, feature_recipe = recipe('feature', ['a'])
    feature_recipe['features'] = {
        'extra': {'default': False, 'on': {'make_args': ['PAYLOAD=extra']}}}
    (feature_source / 'Makefile').write_text(
        'PAYLOAD=default\nall:\n\tprintf "%s" "$(PAYLOAD)" > data\n'
        'install:\n\tmkdir -p $(DESTDIR)/usr/share/feature\n'
        '\tcp data $(DESTDIR)/usr/share/feature/data\n')
    (feature / 'package.json').write_text(json.dumps(feature_recipe))
    meta = json.loads((sdk / 'sdk.json').read_text())
    meta['tpkg_target'] = json.loads(tpkg_image.TARGET.read_text())
    (sdk / 'sdk.json').write_text(json.dumps(meta))
    script = [sys.executable, ROOT / 'tools/tpkg.py']
    cache = base / 'workflow-cache'
    lockfile = base / 'packages.lock'
    original = base / 'lock-source'
    restored = base / 'lock-destination'
    opts = ['--sdk', sdk, '--cache-dir', cache]
    subprocess.run([*script, 'ports', 'sync', '--build-dir', original,
                    '--recipes', recipes, 'feature'], check=True)
    subprocess.run([*script, 'lock', 'create', *opts, '--recipes', recipes,
                    '--build-dir', original, '--feature', 'feature.extra=on', lockfile, 'feature'],
                   check=True)
    record, lookup = tpkg_workflow.read_lock(lockfile)
    assert record['requested'] == ['feature'] and record['runtime'] == ['a', 'feature']
    assert lookup['feature']['features'] == {'extra': True}
    assert lookup['a']['patches'][0]['name'] == '0001-data.patch'
    assert subprocess.check_output([*script, 'lock', 'show', lockfile]).strip()
    bundle = base / 'offline'
    subprocess.run([*script, 'lock', 'export', '--cache-dir', cache,
                    '--directory', bundle, lockfile], check=True)
    offline = [*script, 'lock', 'stage', '--sdk', sdk, '--cache-dir', bundle,
               '--build-dir', base / 'offline-stage', bundle / lockfile.name]
    check = [*script, 'lock', 'plan', *offline[len(script) + 2:]]
    assert 'LOCKED' in subprocess.check_output(check, text=True)
    assert not (base / 'offline-stage/ports-root').exists()
    subprocess.run(offline, check=True)
    (bundle / 'objects' / (lookup['feature']['sha256'] + '.tpkg')).unlink()
    missing = subprocess.run(offline, capture_output=True, text=True)
    assert missing.returncode and 'missing locked package: feature' in missing.stderr
    assert subprocess.run(check, capture_output=True).returncode
    replay = [*script, 'lock', 'stage', *opts, '--build-dir', restored, lockfile]
    subprocess.run(replay, check=True)
    output = restored / 'ports-root'
    assert (output / 'usr/share/feature/data').read_text() == 'extra'
    assert not (restored / 'ports/sources').exists()

    # The image database uses the actual merged paths and native WAL schema.
    (output / 'var').mkdir()
    assembly = json.loads((output / tpkg_image.ASSEMBLY).read_bytes())
    seed = tpkg_image.seed(output, assembly, {'usr/share/a/data'}, inventory,
                           version='0.0.1-test', api='0.0.1', native={})
    tpkg_image.write_database(output, seed)
    with sqlite3.connect(output / tpkg_image.STATE / 'installed.db') as db:
        for name in ('tunix-core', 'tunix-base', 'tunix-tools', 'tunix-drivers-base'):
            path = f'usr/share/doc/{name}/copyright'
            assert db.execute('SELECT name FROM owned WHERE path=?', (path,)).fetchone() == (name,)
            assert 'GPL-2.0-or-later' in (output / path).read_text()
        assert db.execute('PRAGMA journal_mode').fetchone() == ('wal',)
        assert db.execute('SELECT name,manual,held FROM packages ORDER BY name').fetchall() == [
            ('a', 0, 0), ('feature', 1, 0), ('tunix-base', 1, 0),
            ('tunix-core', 0, 1), ('tunix-drivers-base', 0, 0), ('tunix-tools', 0, 0)]
        assert db.execute("SELECT name FROM owned WHERE path='usr/share/a/data'").fetchone() == (
            'tunix-core',)
    key = base / 'key.pem'
    subprocess.run(['openssl', 'genpkey', '-algorithm', 'ED25519', '-out', key], check=True)
    snapshot = base / 'repo'
    subprocess.run([*script, 'repo', 'create', snapshot, '--key', key,
                    '--cache-dir', cache, '--lock', lockfile], check=True)
    assert len(list((snapshot / 'objects').glob('*.tpkg'))) == 2
    assert (snapshot / 'catalog.sig').stat().st_size == 64
    object_path = tpkg.Cache(cache).blob(lookup['feature']['sha256'])
    object_path.write_bytes(b'corrupt')
    rejected(lambda: subprocess.run(replay, check=True), subprocess.CalledProcessError)
    assert (output / 'usr/share/feature/data').read_text() == 'extra'

    # A development output follows its base build without adding an install
    # dependency. A fresh workspace restores both from the same cached build.
    split, _, split_recipe = recipe('split')
    split_recipe['subpackages'] = {'dev': {'paths': ['usr/include/split.h']}}
    split_recipe['install_files'] = [
        {'from': 'data', 'to': 'usr/bin/split-data'},
        {'from': 'data', 'to': 'usr/include/split.h'},
    ]
    (split / 'package.json').write_text(json.dumps(split_recipe))
    split_build = Ports(base / 'split-build', sdk, recipes, cache=cache)
    assert split_build.plan(['split-dev']) == ['split', 'split-dev']
    assert split_build.plan(['split-dev'], runtime_only=True) == ['split-dev']
    try:
        os.umask(0o002)
        split_build.execute('stage', ['split', 'split-dev'])
    finally:
        os.umask(0o022)
    assert not (split_build.build / 'packages/split/root/usr/include').exists()
    split_replay = Ports(base / 'split-replay', sdk, recipes, cache=cache)
    split_replay.execute('stage', ['split', 'split-dev'], binary_only=True)
    for name in ('split', 'split-dev'):
        notice = split_replay.build / 'ports-root/usr/share/doc' / name / 'copyright'
        assert not notice.is_symlink() and notice.stat().st_mode & 0o777 == 0o644
        assert notice.read_text().startswith(f'Package: {name}\n')
        assert 'Fixture redistribution notice' in notice.read_text()
    assert (split_replay.build / 'ports-root/usr/include/split.h').read_text() == 'original\n'
    assert (split_replay.build / 'ports-root/usr/bin/split-data').read_text() == 'original\n'

    # Port names select source recipes. Images and exact locks record binary
    # names, including a development output that depends on a sibling.
    renamed, _, renamed_recipe = recipe('renamed')
    renamed_recipe.update(package_name='libexample1',
                          subpackages={'libexample-dev': {
                              'paths': ['usr/include/example.h'],
                              'runtime_dependencies': ['libexample1']}},
                          install_files=[{'from': 'data', 'to': 'usr/share/example/runtime'},
                                         {'from': 'data', 'to': 'usr/include/example.h'}])
    (renamed / 'package.json').write_text(json.dumps(renamed_recipe))
    assert split_build.plan(['renamed'], runtime_only=True) == ['libexample1']
    assert split_build.plan(['libexample-dev']) == ['libexample1', 'libexample-dev']
    split_build.execute('stage', ['renamed'])
    assert not (split_build.build / 'ports-root/usr/include/example.h').exists()
    split_build.execute('stage', ['libexample-dev'])
    assert (split_build.build / 'ports-root/usr/include/example.h').is_file()
    assert (split_build.build / 'ports-root/usr/share/example/runtime').is_file()

    # Reusing a build reference from another workspace must never lock
    # that workspace's different output in place of the locally staged files.
    package = split_build.build / 'packages/split'
    manifest = json.loads((package / 'manifest.json').read_bytes())
    variant = base / 'split-variant'
    shutil.copytree(package / 'root', variant)
    (variant / 'usr/bin/split-data').write_text('different archive with the same build inputs\n')
    split_build.cache.publish(dict(manifest, files=inventory(variant)), variant, compatible=False)
    split_lock = base / 'split.lock'
    subprocess.run([*script, 'lock', 'create', *opts, '--binary-only', '--recipes', recipes,
                    '--build-dir', split_build.build, split_lock, 'split', 'split-dev'], check=True)
    _, locked = tpkg_workflow.read_lock(split_lock)
    assert locked['split']['manifest'] == tpkg.key(manifest)

    # Publishing an exact rebuild must not churn the shared selection.
    selected = split_build.cache.lookup('selection', manifest['selection_key'])
    shared = dict(manifest, files=inventory(variant))
    checksum = split_build.cache.publish(shared, variant, compatible=True)
    assert checksum != selected[0]
    assert split_build.cache.lookup('selection', manifest['selection_key']) == selected
    fresh = Ports(base / 'split-fresh', sdk, recipes, cache=cache)
    fresh.execute('stage', ['split'], binary_only=True)
    assert (fresh.build / 'ports-root/usr/bin/split-data').read_text() == 'original\n'

    # A workspace also keeps its verified bytes if a legacy publisher has
    # already moved the shared reference. This preserves downstream cache keys.
    consumer, _, consumer_recipe = recipe('split-consumer')
    consumer_recipe.pop('dependencies')
    consumer_recipe['build_dependencies'] = ['split-dev']
    (consumer / 'package.json').write_text(json.dumps(consumer_recipe))
    split_build.execute('stage', ['split-consumer'])
    consumer_manifest = split_build.build / 'packages/split-consumer/manifest.json'
    consumer_inode = consumer_manifest.stat().st_ino
    selection = split_build.cache.ref('selection', manifest['selection_key'])
    selection.write_text(checksum + '\n')
    inode = (package / 'manifest.json').stat().st_ino
    split_build.execute('stage', ['split', 'split-dev', 'split-consumer'], binary_only=True)
    assert (package / 'manifest.json').stat().st_ino == inode
    assert consumer_manifest.stat().st_ino == consumer_inode
    assert (split_build.build / 'ports-root/usr/bin/split-data').read_text() == 'original\n'
    assert (split_build.build / 'ports-root/usr/include/split.h').read_text() == 'original\n'

    # A dangling selection can still be repaired on publication.
    selection.write_text('0' * 64 + '\n')
    repaired = split_build.cache.publish(shared, variant, compatible=True)
    assert split_build.cache.lookup('selection', manifest['selection_key'])[0] == repaired

print('PASS: pinned archives, ordered patches, source preservation, dependency caches, manifests and staging exclusion')
