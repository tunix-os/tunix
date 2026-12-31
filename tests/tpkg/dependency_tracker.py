#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Exercise real ELF, source, split-output and cache transitions without a guest."""
import contextlib
import io
import json
import os
from pathlib import Path
import sys
import tempfile
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / 'tools'))

import ports
import tpkg
import tpkg_abi as abi
import port_inputs


def refused(operation, fragment):
    try:
        operation()
    except ValueError as error:
        assert fragment in str(error), error
    else:
        raise AssertionError('expected refusal: ' + fragment)


FLAGS = '-nostdlib -shared -fPIC -Wl,-z,shstk,-z,now,--hash-style=sysv'
SUPPLIER = f"""all:
	gcc -c -fPIC source.c -o api.o
	gcc {FLAGS} -Wl,-soname,libsample.so.1 api.o -o libsample.so.1.0
	ar rcs libsample.a api.o

install:
	install -Dm755 libsample.so.1.0 $(DESTDIR)/usr/lib/libsample.so.1.0
	ln -s libsample.so.1.0 $(DESTDIR)/usr/lib/libsample.so.1
	ln -s libsample.so.1 $(DESTDIR)/usr/lib/libsample.so
	install -Dm644 libsample.a $(DESTDIR)/usr/lib/libsample.a
	install -Dm644 api.h $(DESTDIR)/usr/include/api.h
	install -Dm644 unused.h $(DESTDIR)/usr/include/unused.h
	install -Dm644 readme $(DESTDIR)/usr/share/doc/sample/readme
"""


def consumer(archive):
    link = '$(TUNIX_SYSROOT)/usr/lib/libsample.a' if archive else '-L$(TUNIX_SYSROOT)/usr/lib -lsample'
    name = 'static' if archive else 'dynamic'
    return f"""all:
	cp $(TUNIX_SYSROOT)/usr/share/generator/active generated.h
	gcc {FLAGS} -Wl,-z,defs,-soname,lib{name}.so.1 -I$(TUNIX_SYSROOT)/usr/include \
	    use.c {link} -o lib{name}.so.1
install:
	install -Dm755 lib{name}.so.1 $(DESTDIR)/usr/lib/lib{name}.so.1
"""


class Fixture:
    def __init__(self, root):
        self.root = root
        self.sdk = root / 'sdk'
        self.cache = root / 'cache'
        self.recipes = root / 'ports'
        (self.sdk / 'sysroot/usr/lib').mkdir(parents=True)
        self.headers = self.sdk / 'sysroot/usr/include'
        self.headers.mkdir()
        (self.headers / 'active.h').write_text('#define ACTIVE 1\n')
        self.profile = dict(target='x86_64-unknown-tunix', flags=[],
                            tpkg_target=json.loads((ROOT / 'tools/tpkg-target.json').read_bytes()))
        (self.sdk / 'sdk.json').write_text(json.dumps(self.profile))

    def recipe(self, name, makefile, **options):
        directory = self.recipes / name
        directory.mkdir(parents=True)
        source = self.root / ('source-' + name)
        source.mkdir()
        (source / 'COPYING').write_text('Fixture redistribution notice\n')
        (source / 'Makefile').write_text(makefile)
        recipe = dict(version=1, name=name, build_system='make',
                      source=dict(kind='local', path=str(source.relative_to(ROOT))), **options)
        (directory / 'package.json').write_text(json.dumps(recipe))
        return source

    def workspace(self, name='builder', **kwargs):
        return ports.Ports(self.root / name, self.sdk, self.recipes, cache=self.cache, **kwargs)


def exercise(root):
    fixture = Fixture(root)
    lib = fixture.recipe('sample', SUPPLIER, package_name='libsample1', package_version='1.10', subpackages={
        'libsample-dev': dict(paths=['usr/lib/libsample.a', 'usr/lib/libsample.so', 'usr/include'],
                              runtime_dependencies=['libsample1'])})
    definition = 'int api(void) { return 7; }\n'
    (lib / 'source.c').write_text(definition + 'int unused(void) { return 5; }\n')
    (lib / 'api.h').write_text('int api(void);\n#define EXTRA 0\n')
    (lib / 'unused.h').write_text('#define UNUSED 0\n')
    (lib / 'readme').write_text('release notes\n')
    unused = fixture.recipe('unused', 'all:\n\ttrue\ninstall:\n\tinstall -Dm644 tool $(DESTDIR)/usr/bin/tool\n')
    (unused / 'tool').write_text('unused build tool')
    generator = fixture.recipe('generator', """all:
	true
install:
	install -Dm644 -t $(DESTDIR)/usr/share/generator template other
	ln -s template $(DESTDIR)/usr/share/generator/current
	ln -s current $(DESTDIR)/usr/share/generator/active
""")
    (generator / 'template').write_text('#define GENERATED 0\n')
    (generator / 'other').write_text('#define GENERATED 2\n')
    for name in ['dynamic', 'static']:
        source = fixture.recipe(name, consumer(name == 'static'),
            runtime_dependencies=['absent | sample>=1.9,<2'] if name == 'dynamic' else [],
            build_dependencies=['libsample-dev=0:1.10-0', 'unused', 'absent|generator>=0,<1'])
        (source / 'use.c').write_text(
            '#include <api.h>\n#include <active.h>\n#include "generated.h"\n'
            'int call(void) { return api() + EXTRA + ACTIVE + GENERATED; }\n')

    host = fixture.workspace()

    def stage(*names, **options):
        host.execute('stage', names, **options)
        return host.resolver.built

    def manifest(name):
        return json.loads((host.build / 'packages' / name / 'manifest.json').read_bytes())

    def plan(*names):
        buffer = io.StringIO()
        with contextlib.redirect_stdout(buffer):
            host.execute('plan', names)
        return buffer.getvalue()

    assert 'REBUILD' in plan('dynamic') and not (host.work / 'sources').exists()
    assert stage('dynamic', 'static') == {'dynamic', 'static', 'libsample1', 'libsample-dev',
                                         'unused', 'generator'}
    original = manifest('dynamic')
    assert original['runtime_dependencies'] == ['absent|libsample1>=1.9,<2']
    assert original['build_dependencies'][0] == 'libsample-dev=0:1.10-0'
    # Check the version on both the source alias and its split development output.
    provider = fixture.recipes / 'sample/package.json'
    saved = provider.read_bytes()
    provider.write_text(json.dumps(dict(json.loads(saved), package_version='1.8')))
    refused(lambda: plan('dynamic'), 'dynamic requires absent | sample>=1.9,<2')
    refused(lambda: host.plan(['static']), 'static requires libsample-dev=0:1.10-0')
    refused(lambda: host.check_interfaces({'dynamic': (original, None),
            'libsample1': (dict(manifest('libsample1'), package_version='1.8'), None)}),
            'dynamic requires absent|libsample1>=1.9,<2')
    provider.write_bytes(saved)
    assert original['interfaces']['requires'] == {'libsample.so.1': {'api': 'FUNC'}}
    assert original['build_inputs']['libsample-dev']['paths'] == ['usr/include/api.h']
    assert 'usr/lib/libsample.a' in manifest('static')['build_inputs']['libsample-dev']['paths']
    assert not manifest('static')['interfaces']['requires']
    assert 'unused' not in original['build_inputs']
    assert original['sdk_headers']['paths'] == ['usr/include/active.h']
    assert original['build_inputs']['generator']['paths'] == [
        'usr/share/generator/' + path for path in ('active', 'current', 'template')]
    assert not stage('dynamic', 'static', binary_only=True)

    # A different checkout umask and an untracked empty directory do not
    # change tracked source. An executable bit can change the build.
    local = root / 'source-dynamic/use.c'
    empty = fixture.recipes / 'dynamic/patches'
    empty.mkdir()
    legacy_pin = ports.digest(empty.parent, skip=empty.parent / 'package.json')
    assert legacy_pin in port_inputs.checkout_pins(empty.parent, recipe=True)
    local.chmod(0o664)
    assert not stage('dynamic', binary_only=True)
    empty.rmdir()
    local.chmod(0o755)
    refused(lambda: stage('dynamic', binary_only=True), 'source or patch changed')
    local.chmod(0o644)
    assert not stage('dynamic', binary_only=True)

    # A local manifest alone cannot erase the import requirements on file.
    damaged = manifest('dynamic')
    damaged['interfaces']['requires'].clear()
    (host.build / 'packages/dynamic/manifest.json').write_bytes(tpkg.json_bytes(damaged))
    assert 'RESTORE' in plan('dynamic') and manifest('dynamic') == damaged
    assert not stage('dynamic', binary_only=True) and manifest('dynamic') == original

    # Two independent roots can be individually sound but collide in the
    # loader's search path. Reject that closure before publishing a lock.
    shadow = fixture.recipe('shadow', """all:
	true
install:
	install -Dm755 library $(DESTDIR)/lib/libsample.so.1
""")
    (shadow / 'library').write_bytes((host.build / 'packages/libsample1/root/usr/lib/libsample.so.1').read_bytes())
    stage('shadow')
    for action in ('plan', 'runtime', 'resolve', 'stage'):
        refused(lambda: host.execute(action, ['shadow', 'dynamic'], binary_only=True), 'ambiguous provider')

    standalone = fixture.workspace('standalone')
    # Simulate a mirror containing only runtime archives. A development
    # output and a generator are required to compile, never to install.
    absent = []
    for name in ('libsample-dev', 'unused', 'generator'):
        _, archive = host.cache.lookup('build', manifest(name)['build_key'])
        absent.append(archive)
        archive.rename(archive.with_suffix('.off'))
    standalone.execute('stage', ['dynamic'], binary_only=True)
    assert {p.name for p in (standalone.build / 'packages').iterdir()} == {'dynamic', 'libsample1'}
    for archive in absent:
        archive.with_suffix('.off').rename(archive)

    # A changed implementation, extra API and removal of an unused export
    # preserve the dynamic consumer, but its archive-linked peer must relink.
    (lib / 'source.c').write_text('int api(void) { return 9; }\nint added(void) { return 0; }\n')
    assert 'CHECK' in plan('dynamic')
    assert stage('dynamic', 'static') == {'libsample1', 'libsample-dev', 'static'}
    assert manifest('dynamic') == original
    assert 'dynamic' not in stage('dynamic', binary_only=True)
    refused(lambda: stage('dynamic', binary_only=True, exact=True), 'exact')
    assert stage('dynamic', exact=True) == {'dynamic'}
    exact = manifest('dynamic')
    assert exact['build_key'] != original['build_key'] and exact['interfaces'] == original['interfaces']

    # A changed document or an unopened header must not reach either consumer.
    (lib / 'readme').write_text('revised release notes\n')
    (lib / 'unused.h').write_text('#define UNUSED 1\n')
    (unused / 'tool').write_text('another version')
    assert stage('dynamic', 'static') == {'libsample1', 'libsample-dev'}
    (lib / 'api.h').write_text('int api(void);\n#define EXTRA 1\n')
    stage('libsample1')
    assert 'headers' in plan('dynamic')
    assert stage('dynamic', 'static') == {'dynamic', 'static', 'unused'}
    old_generator = host.cache.lookup('build', manifest('generator')['build_key'])[1]
    (generator / 'template').write_text('#define GENERATED 1\n')
    proposed = plan('dynamic')
    assert 'REBUILD  generator' in proposed and 'CHECK    dynamic' in proposed
    refused(lambda: host.execute('plan', ['dynamic'], binary_only=True), 'binary-only plan')
    assert stage('dynamic', 'static') == {'dynamic', 'static', 'generator'}
    # The workspace now holds the wrong generated version. A cached
    # consumer from before the edit is sufficient even with no generator.
    (generator / 'template').write_text('#define GENERATED 0\n')
    old_generator.rename(old_generator.with_suffix('.off'))
    assert not stage('dynamic', binary_only=True)
    old_generator.with_suffix('.off').rename(old_generator)
    (generator / 'template').write_text('#define GENERATED 1\n')
    assert not stage('dynamic', binary_only=True)
    # The old destination is still there. A change only to the link in the
    # middle of the path must trigger a rebuild with the new generator data.
    makefile = generator / 'Makefile'
    makefile.write_text(makefile.read_text().replace('ln -s template', 'ln -s other'))
    assert stage('dynamic', 'static') == {'dynamic', 'static', 'generator'}
    assert 'usr/share/generator/other' in manifest('dynamic')['build_inputs']['generator']['paths']
    (fixture.headers / 'other.h').write_text('/* untouched by these programs */\n')
    assert not stage('dynamic', 'static', binary_only=True)
    header = fixture.headers / 'active.h'
    before = tpkg.file_hash(header)
    header.write_text('#define ACTIVE 1\n#define ANOTHER_OPTION 2\n')
    assert 'SDK headers' in plan('dynamic')
    pair = dict(before=before, after=tpkg.file_hash(header), legacy=before)
    with patch.dict(port_inputs.SDK_ADDITIONS, {'usr/include/active.h': pair}):
        assert not stage('dynamic', 'static', binary_only=True)
        # Interface flags are a later, independent additive SDK revision.
        header.write_text('#define ACTIVE 1\n#define ANOTHER_OPTION 2\n#define IFF_UP 1\n')
        pair['interface_flags'] = tpkg.file_hash(header)
        assert not stage('dynamic', 'static', binary_only=True)
        # A further unreviewed edit cannot reuse the same compatibility edge.
        header.write_text('#define ACTIVE 3\n#define ANOTHER_OPTION 2\n')
        assert 'SDK headers' in plan('dynamic')
    (fixture.headers / 'active.h').write_text('#define ACTIVE 2\n')
    assert 'SDK headers' in plan('dynamic')
    assert stage('dynamic', 'static') == {'dynamic', 'static'}

    # Neither a manually declared break nor a vanished import can be hidden
    # by an unrelated available artifact built for an older provider.
    recipe_path = fixture.recipes / 'sample/package.json'
    recipe = json.loads(recipe_path.read_bytes())
    recipe['abi_revision'] = 1
    recipe_path.write_text(json.dumps(recipe))
    before_break = manifest('dynamic')
    stage('libsample1')
    assert 'ABI revision' in plan('dynamic')
    assert stage('dynamic') == {'dynamic'}
    assert manifest('dynamic')['build_key'] != before_break['build_key']
    assert manifest('dynamic')['interfaces']['dependencies']['libsample1'] == 1
    (lib / 'source.c').write_text('int added(void) { return 2; }\n')
    stage('libsample1')
    assert 'libsample.so.1 api' in plan('dynamic')
    refused(lambda: stage('dynamic', binary_only=True), 'api')
    (lib / 'Makefile').write_text(SUPPLIER.replace('libsample.so.1', 'libsample.so.2'))
    stage('libsample1')
    refused(lambda: stage('dynamic', binary_only=True), 'SONAME')

    # Metadata is recoverable from the original immutable objects. Keep only
    # pre-tracker archives in a different, unindexed cache and no workspaces.
    (lib / 'Makefile').write_text(SUPPLIER)
    (lib / 'source.c').write_text(definition)
    recipe.pop('abi_revision')
    recipe_path.write_text(json.dumps(recipe))
    stage('dynamic', exact=True)
    fixture.cache = root / 'legacy'
    migrated = fixture.workspace('migrated')
    archives = {}
    for name in host.order:
        record = manifest(name)
        for field in ('request_key', 'interfaces', 'build_inputs', 'sdk_headers'):
            record.pop(field, None)
        path = root / 'artifact'
        tpkg.pack(path, record, host.build / 'packages' / name / 'root')
        target = migrated.cache.blob(tpkg.file_hash(path))
        target.parent.mkdir(exist_ok=True, parents=True)
        path.rename(target)
        archives[name] = target
    dev = archives['libsample-dev']
    dev.rename(dev.with_suffix('.off'))
    migrated.execute('stage', ['libsample1'], binary_only=True)
    dev.with_suffix('.off').rename(dev)
    migrated.execute('stage', ['dynamic'], binary_only=True)
    assert not (migrated.work / 'sources').exists()
    assert migrated.resolver.choices['dynamic'].interface['requires'] == original['interfaces']['requires']
    assert 'interfaces' not in migrated.resolver.choices['dynamic'].manifest
    assert len(list((fixture.cache / 'objects').iterdir())) == len(host.order)
    # A cache without the original source exports may not infer a contract
    # using the replacement provider.
    (lib / 'source.c').write_text('int unrelated(void) { return 0; }')
    migrated.execute('stage', ['libsample1'])
    refused(lambda: migrated.execute('stage', ['dynamic'], binary_only=True), 'api')


def missing_feedback_binary(root):
    # A local profile can outlive the corresponding archives. The ordinary
    # producer stays usable in binary-only images, even for a split output.
    fixture = Fixture(root)
    fixture.profile['flags'] = ['-O2', '-flto']
    (fixture.sdk / 'sdk.json').write_text(json.dumps(fixture.profile))
    fixture.recipe('training', 'all:\n\ttrue\ninstall:\n'
                   '\tinstall -Dm644 COPYING $(DESTDIR)/usr/share/example/license\n'
                   '\tinstall -Dm644 Makefile $(DESTDIR)/usr/share/example/example.mk\n',
                   optimization={'pgo': {'training': 'sqlite', 'revision': 1}},
                   subpackages={'training-dev': {'paths': ['usr/share/example/example.mk']}})
    fixture.workspace().execute('stage', ['training', 'training-dev'])
    reader = fixture.workspace('reader')
    with patch.object(reader.profiles, 'pin', return_value={'digest': '1' * 64}):
        reader.execute('stage', ['training-dev', 'training'], binary_only=True)
        assert not reader.resolver.built
        assert not reader.resolver.choices['training'].manifest['optimization'].get('pgo')
        reader.execute('stage', ['training-dev'], binary_only=True, exact=True)
        assert not reader.resolver.built
        reader.profiles.trials.add('training')
        refused(lambda: reader.execute('stage', ['training-dev'], binary_only=True),
                'no compatible binary package')
        refused(lambda: reader.execute('sample', ['training'], binary_only=True),
                'no compatible binary package')


def native_product(root):
    """Reproduce an SDK archive change with an already-linked guest product."""
    fixture = Fixture(root)
    sdk = fixture.sdk
    host = fixture.workspace()
    source = fixture.recipe('compiler', 'all:\n\ttrue\ninstall:\n'
                            '\tinstall -Dm644 lib.a $(DESTDIR)/usr/lib/lib.a\n')
    (source / 'lib.a').write_text('initial compiler support')
    recipe = fixture.recipes / 'perl'
    recipe.mkdir()
    pin = 'a' * 64
    (recipe / 'package.json').write_bytes(tpkg.json_bytes(dict(
        version=1, name='perl', source=dict(kind='archive', sha256=pin),
        build_system='native-product', build_dependencies=['compiler'])))
    product = host.build / 'native-products/perl'
    (product / 'usr/bin').mkdir(parents=True)
    (product / 'usr/share/licenses/perl').mkdir(parents=True)
    (product / 'usr/share/licenses/perl/Artistic').write_text('Fixture license')
    (product / 'usr/bin/perl').write_text('saved guest build')
    receipt = dict(tree=ports.digest(product), inputs=dict(
        recipe=ports.digest(recipe), source=pin, sdk=tpkg.file_hash(sdk / 'sdk.json'),
        compiler_lock='b' * 64, script=tpkg.file_hash(ROOT / 'tests/toolchain/native-perl.sh'),
        extraction=tpkg.file_hash(ROOT / 'tools/native_package_extract.py')))
    product.with_suffix('.json').write_bytes(tpkg.json_bytes(receipt))
    host.execute('stage', ['perl'])
    original = host.resolver.choices['perl'].manifest
    assert original['build_inputs'] == {} and original['native_product'] == receipt
    (source / 'lib.a').write_text('new compiler support')
    host.execute('stage', ['compiler'])
    host.execute('stage', ['perl'], binary_only=True)
    assert host.resolver.choices['perl'].manifest == original
    refused(lambda: host.execute('stage', ['perl'], binary_only=True, exact=True), 'exact dependency')


def choices():
    def supplier(version):
        return dict(name='supply', package_version='1', provides=['api=' + version, 'bare'])

    scope = {'old': supplier('2.9'), 'new': supplier('5.0')}
    refused(lambda: tpkg.providers({'double': dict(provides=['api=2.9', 'api=5.0'])}),
            'ambiguous capability')
    rule = 'absent|api>=3.0,<5.0'
    index = tpkg.providers(scope)
    refused(lambda: tpkg.resolve('consumer', rule, index), 'no matching provider')
    refused(lambda: tpkg.resolve('consumer', 'bare>=1', index), 'no matching provider')
    assert tpkg.resolve('consumer', 'bare', index) in scope
    for version in ['3.0', '3.10', '4.0', '4.99.99']:
        index = tpkg.providers(dict(scope, eligible=supplier(version)))
        assert tpkg.resolve('consumer', rule, index) == 'eligible'
        assert tpkg.resolve('consumer', 'old>2 | api>=3.0, <5.0 | new', index) == 'eligible'
        assert tpkg.resolve('consumer', 'new|api>=3.0,<5.0', index) == 'new'
    for bad in ['x||y', 'x|', '|x', 'x>=1,', 'x,>2', 'x>=1,y<2', 'x>=1,,<2']:
        refused(lambda: list(tpkg.alternatives(bad)), 'invalid dependency')


def contracts():
    assert abi.private_paths('(RUNPATH)  [${ORIGIN}/lib:$ORIGIN]') == ['lib', '']
    sibling = '(RUNPATH) [$ORIGIN/../lib/application]'
    assert abi.private_paths(sibling, 'usr/bin/application') == ['../lib/application']
    refused(lambda: abi.private_paths(sibling, 'usr/share/app'), 'private RUNPATH')
    files = {'usr/lib/demo/libx.so': dict(kind='link', target='libx.so.1'),
             'usr/lib/demo/libx.so.1': dict(kind='file', hardlink='usr/lib/demo/libx.so.1.0')}
    assert abi._resolve(files, 'usr/lib/demo/libx.so') == 'usr/lib/demo/libx.so.1.0'
    files['usr/lib/demo/libx.so.1'] = dict(kind='link', target='libx.so')
    assert abi._resolve(files, 'usr/lib/demo/libx.so') is None
    for invalid in ('', '.', '/lib', '$ORIGIN:', '$ORIGIN/../lib', '$ORIGIN//lib',
                    '$ORIGIN/../lib/', '$ORIGIN/../lib/../test', '$ORIGIN/../share/app', '$OTHER'):
        refused(lambda: abi.private_paths(f'(RUNPATH) [{invalid}]'), 'private RUNPATH')
    provider = dict(name='tool', package_version='1.10', package_epoch=1, package_revision=3)
    for rule in ('tool>0:9', 'tool>=1:1.10-3', 'tool=1:1.10', 'tool<1:1.10-4',
                 'tool<=1:1.010-3', 'tool>1:1.10~rc1'):
        tpkg.require_version('consumer', rule, provider)
    for rule in ('tool>=2:1', 'tool<1:1.9', 'tool=1:1.10-2'):
        refused(lambda: tpkg.require_version('consumer', rule, provider), 'consumer requires')
    for rule in ('tool=>1', 'tool>=', 'tool==10', 'tool >= 3'):
        refused(lambda: tpkg.relation(rule), 'invalid dependency')

    supplied = abi.public_interface([])
    supplied['provides']['libx.so'] = {'answer': 'OBJECT8', 'counter': 'TLS4'}
    needed = abi.public_interface([])
    needed['requires']['libx.so'] = {'answer': 'OBJECT4'}
    assert 'OBJECT8' in abi.incompatibility(needed, {'libx': supplied})
    needed['requires']['libx.so'] = {'counter': 'TLS8'}
    assert 'TLS4' in abi.incompatibility(needed, {'libx': supplied})
    needed['requires']['libx.so'] = {}
    assert 'SONAME' in abi.incompatibility(needed, {})
    refused(lambda: abi.revision({'abi_revision': -1}), 'abi_revision')
    refused(lambda: abi.revision({'abi_revision': 1 << 63}), 'abi_revision')
    refused(lambda: abi.validate(dict(needed, version=2)), 'interface')
    runtime = abi.public_interface([dict(soname='libc.so.1', exports={'puts': 'FUNC'}, needed=[])])
    leaf = abi.public_interface([dict(soname='libleaf.so', exports={'value': 'FUNC'}, needed=[])])
    bridge = abi.public_interface([dict(soname='libbridge.so', exports={}, needed=['libleaf.so'])])
    application = abi.public_interface([])
    scope = {'@runtime': runtime, 'leaf': leaf, 'bridge': bridge, 'app': application}
    image = dict(path='usr/bin/app', soname=None, imports=['puts', 'value'],
                 needed=['libc.so.1', 'libbridge.so'])
    abi.bind('app', [image], scope, ['bridge'])
    assert application['requires'] == {'libc.so.1': {'puts': 'FUNC'}, 'libbridge.so': {},
                                        'libleaf.so': {'value': 'FUNC'}}
    abi.check_runtime(scope)
    refused(lambda: abi.check_runtime(dict(scope, duplicate=leaf)), 'ambiguous provider')
    bridge['links']['libbridge.so'] = []
    refused(lambda: abi.check_runtime(scope), 'no longer loads libleaf.so')
    bridge['links']['libbridge.so'] = ['libleaf.so']
    runtime['provides']['libc.so.1'] = {}
    refused(lambda: abi.check_runtime(scope), 'libc.so.1 puts')
    files = {'usr/lib/a.a': dict(kind='file', sha256='a'),
             'usr/lib/libx.so.1': dict(kind='file', sha256='b')}
    record = dict(name='input', files=files)
    fallback = port_inputs.capture([record], {None}, ['input'])
    assert fallback['input']['paths'] == ['usr/lib/a.a']
    seen = {'usr/include/v2/module.h'}
    links = {'usr/include/current': dict(kind='link', target='v2'),
             'usr/include/module.h': dict(kind='link', target='current/module.h'),
             'usr/include/cycle': dict(kind='link', target='cycle')}
    port_inputs._include_aliases(seen, [links])
    assert seen == {'usr/include/current', 'usr/include/module.h', 'usr/include/v2/module.h'}


if __name__ == '__main__':
    contracts()
    choices()
    os.umask(0o022)
    with tempfile.TemporaryDirectory(dir=ROOT / 'build', prefix='tpkg-contracts-') as temporary:
        exercise(Path(temporary))
        native_product(Path(temporary) / 'native')
        missing_feedback_binary(Path(temporary) / 'feedback')
    print('PASS: ABI requirements, source dependencies, lazy staging and legacy migration')
