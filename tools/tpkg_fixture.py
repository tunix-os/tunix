# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Generate a host package and verify the native tpkg prerequisites."""

from contextlib import closing, contextmanager
from functools import partial
from http.server import SimpleHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
import hashlib
import json
import os
import shutil
import ssl
import sqlite3
import subprocess
import tempfile
import threading
import time

import ports
import tpkg
import tpkg_abi as abi
import tpkg_repo
from httpget_fixture import guest_command
from iommu_test import qmp_commands
from pci_group_fixture import configure
from smoke import SGR
from terminal_fixture import Keyboard, has_shell_prompt

DATABASE = '/home/tpkg-test.db'
WAL_DB = '/var/lib/tpkg/installed.db'


def registration_seeds(seed, destination, system_packages, vm):
    record = json.loads(seed.read_bytes())
    (destination / 'registration.json').write_bytes(seed.read_bytes())
    archive, = system_packages.glob('tunix-drivers-base-*.tpkg')
    shutil.copyfile(archive, destination / 'tunix-drivers-base.tpkg')
    # Exercise an independently packaged executable across a real PID 1 reboot.
    with tempfile.TemporaryDirectory(dir=system_packages) as temporary:
        work = Path(temporary)
        root = work / 'payload'
        drivers = root / 'usr/libexec/drivers'
        drivers.mkdir(parents=True)
        for directory in root.rglob('*'):
            directory.chmod(0o755)
        name = 'local-e1000e-drv'
        image = drivers / name
        subprocess.run(['strip', '-g', '-o', image, vm / 'userspace/e1000e-drv.elf'], check=True)
        image.chmod(0o755)
        cli = Path('data/driver-sdk/driverctl').resolve()
        subprocess.run([cli, 'keygen', work / 'key'], check=True)
        key = subprocess.check_output(['openssl', 'pkey', '-pubin', '-in', work / 'key/public.pem',
                                       '-pubout', '-outform', 'DER'])
        (destination / (hashlib.sha256(key).hexdigest() + '.der')).write_bytes(key)
        subprocess.run([cli, 'sign', work / 'key/private.pem', image, name, 'nic', '8086:10d3',
                        drivers / (name + '.record')], check=True,
                       env=dict(os.environ, TUNIX_DRIVER_SDK=str(vm / 'generated/driver-contract')))
        base = next(x['manifest'] for x in record['packages'] if x['manifest']['name'] == 'tunix-drivers-base')
        manifest = dict(version=tpkg.FORMAT, format='tpkg', name='local-ethernet',
                        package_version='1', package_revision=0, package_epoch=0,
                        target=base['target'], runtime_dependencies=base['runtime_dependencies'],
                        files=ports.inventory(root))
        tpkg.pack(destination / 'local-ethernet.tpkg', manifest, root)
        from driver_sdk import generate
        catalog = vm / 'generated/driver-contract'
        api = json.loads((catalog / 'e1000e.json').read_text())['api']
        for variant in ('previous', 'next'):
            alternate = work / variant
            generate(alternate, api + '-' + variant)
            subprocess.run(['objcopy', '--update-section',
                            f'.note.tunix.driver={alternate / "e1000e.note"}', image], check=True)
            manifest['files'] = ports.inventory(root)
            tpkg.pack(destination / f'local-ethernet-{variant}.tpkg', manifest, root)
    archive, = system_packages.glob('tunix-tools-*.tpkg')
    with tempfile.TemporaryDirectory(dir=system_packages) as temporary:
        workspace = Path(temporary)
        manifest = tpkg.unpack(archive, workspace, lambda item: item['name'] == 'tunix-tools',
                               ports.inventory)
        root = workspace / 'root'
        (root / 'usr/share/tunix-tools-updated').write_text('updated tools\n')
        manifest.update(package_revision=manifest['package_revision'] + 1,
                        files=ports.inventory(root))
        tpkg.pack(destination / 'tunix-tools.tpkg', manifest, root)
    ip = next(row for row in record['owned'] if row['path'] == 'bin/ip')
    original = ip['hash']
    ip['hash'] = '0' * 64
    (destination / 'wrong-registration.json').write_text(json.dumps(record))
    ip['hash'] = original
    system = {'tunix-core', 'tunix-drivers-base', 'tunix-tools'}
    # On the original single-package layout, the base owned libc too.
    runtime = next(entry['manifest']['interfaces'] for entry in record['packages']
                   if entry['manifest']['name'] == 'tunix-core')
    record['packages'] = [entry for entry in record['packages']
                          if entry['manifest']['name'] not in system]
    base = next(entry for entry in record['packages'] if entry['manifest']['name'] == 'tunix-base')
    base['manifest'].update(package_version='1', runtime_dependencies=[], interfaces=runtime)
    for row in record['owned']:
        if row['name'] in system:
            row['name'] = 'tunix-base'
    (destination / 'legacy-registration.json').write_text(json.dumps(record))


def interface_fixtures(work, fixtures, key, package):
    """Use real, freestanding DSOs and let the guest loader call the consumer."""
    def library(soname, code, *inputs, revision=0):
        root = work / 'elf'
        output = root / 'usr/lib' / soname
        output.parent.mkdir(parents=True, exist_ok=True)
        subprocess.run(['gcc', '-fPIC', '-shared', '-nostdlib', '-Wl,--hash-style=sysv,-z,now,-z,shstk',
                        '-Wl,-soname,' + soname, '-x', 'c', '-', '-x', 'none', *inputs, '-o', output],
                       check=True, text=True, input=code)
        files = {'usr/lib/' + soname: {'kind': 'file'}}
        images = abi.scan(root, files)
        return output, images, abi.public_interface(images, revision)

    provider = 'libtpkgapi.so.1'
    installed = 'usr/lib/' + provider
    client = 'usr/lib/libtpkgconsumer.so.1'
    first, _, contract = library(provider, 'int api(void) { return 1; } int retired(void) { return 0; }')
    original = package('abi-lib', 1, {installed: first.read_bytes()}, interfaces=contract)
    package('abi-shadow', 1, {'lib/' + provider: first.read_bytes()}, interfaces=contract)
    impossible = abi.public_interface([])
    impossible['requires']['libc.so.1'] = {'tpkg_never_exported': 'FUNC'}
    package('abi-unsupported', 1, {'usr/share/abi-unsupported': 'test'}, interfaces=impossible)
    module, images, required = library('libtpkgconsumer.so.1',
        'int api(void); int invoke(void) { return api(); }', first)
    abi.bind('abi-app', images, {'abi-lib': contract, 'abi-app': required}, ['abi-lib'])
    assert required['requires'] == {provider: {'api': 'FUNC'}}
    # The original client predates in-archive interfaces. It gets its exact
    # requirements from the signed catalog, even after a later local upgrade.
    application = package('abi-app', 1, {client: module.read_bytes()}, ['abi-lib'])
    tpkg_repo.publish(fixtures / 'abi-initial', key, [application, original],
                      {tpkg.file_hash(application): required})
    packages = []
    for version, code, revision in [
            (2, 'int api(void) { return 2; } int added(void) { return 3; }', 0),
            (3, 'int renamed(void) { return 3; }', 0),
            (4, 'int api;', 0),
            (5, 'int api(void) { return 5; }', 1)]:
        image, _, interface = library(provider, code, revision=revision)
        packages.append(package('abi-lib', version, {installed: image.read_bytes()}, interfaces=interface))
    tpkg_repo.publish(fixtures / 'abi-upgrade', key, packages)
    required['dependencies']['abi-lib'] = 1
    updated = package('abi-app', 2, {client: module.read_bytes()}, ['abi-lib'], interfaces=required)
    tpkg_repo.publish(fixtures / 'abi-next', key, [updated, packages[-1]])


def prepare(work, overlay):
    payload = work / 'payload'
    payload.mkdir()
    (payload / 'payload').write_bytes(b'Tunix package\0')
    fixtures = overlay / 'usr/share/tpkg-test'
    fixtures.mkdir(parents=True)
    manifest = dict(version=tpkg.FORMAT, format='tpkg', name='fixture',
                    files=ports.inventory(payload))
    tpkg.pack(fixtures / 'fixture.tpkg', manifest, payload)


    target = json.loads(Path(__file__).with_name('tpkg-target.json').read_bytes())

    def package(name, version, paths, requires=(), links=(), **metadata):
        tree = work / f'{name}-{version}'
        tree.mkdir()
        for relative, value in paths.items():
            location = tree / relative
            location.parent.mkdir(parents=True, exist_ok=True)
            if isinstance(value, bytes):
                location.write_bytes(value)
                location.chmod(0o755)
            else:
                location.write_text(value + '\n')
        for directory in tree.rglob("*"):
            if directory.is_dir():
                directory.chmod(0o755)
        for relative, link in links:
            (tree / relative).symlink_to(link)
        archive = fixtures / f'{tree.name}.tpkg'
        profiles = {}
        if name == 'profile-fixture':
            profiles['capability_profiles'] = [dict(name='package-bind', entry='/usr/bin/package-bind',
                launcher_uid=0, uid=1001, gid=1001, family=4, port=22)]
        tpkg.pack(archive, dict(**profiles, **metadata, version=tpkg.FORMAT, format='tpkg', name=name,
                                 package_version=str(version), package_epoch=0, package_revision=0,
                                 runtime_dependencies=list(requires), target=target,
                                 files=ports.inventory(tree)), tree)
        return archive

    assembly = json.loads((overlay / '.tpkg-assembly.json').read_bytes())
    manager = next(manifest for manifest in assembly['packages'] if manifest['name'] == 'tpkg')
    package('tpkg', 1, {f'usr/bin/{name}': (overlay / 'usr/bin' / name).read_bytes()
                        for name in ('tpkg', 'capctl', 'profile-run')},
            manager['runtime_dependencies'])
    native = (overlay / 'usr/bin/tpkg-interrupt').read_bytes()
    app1 = package('app', 1, {'usr/share/tpkg-app/value': 'version1', 'etc/tpkg-test.conf': 'vendor1',
                               'usr/share/tpkg-app/probe': native},
                   ['missing>=1 | example>=1,<2'], [('usr/share/tpkg-app/alias', 'value')])
    app2 = package('app', 2, {'usr/share/tpkg-app/value': 'version2', 'etc/tpkg-test.conf': 'vendor2',
                               'usr/share/tpkg-app/probe': native},
                   ['missing>=1 | example>=1,<2'])
    dependency = package('example', 1, {'usr/share/tpkg-example/value': 'library'})
    package('low', 1, {'usr/share/low': 'low'}, provides=['api=2.9', 'bare'])
    package('high', 1, {'usr/share/high': 'high'}, provides=['api=5.0'])
    package('middle', 1, {'usr/share/middle': 'middle'}, provides=['api=3.1'])
    package('other-api', 2, {'usr/share/other-api': 'alternate'})
    package('double-api', 1, {'usr/share/double-api': 'invalid'}, provides=['api=2.9', 'api=5.0'])
    package('range-test', 1, {'usr/share/range-test': 'ok'},
            ['other-api>=2,<=4 | api>=3.0,<5.0', 'bare'])
    package('bare-test', 1, {'usr/share/bare-test': 'bad'}, ['bare>=1'])
    package('interrupted', 1, {f'usr/share/tpkg-interrupted/{i:03d}': 'replayed'
                               for i in range(192)})
    package('foreign', 1, {'usr/share/tpkg-foreign/program': b'\x7fELF'})
    package('collision', 1, {'usr/share/tpkg-app/value': 'overwrite'})
    package('tools-api-mismatch', 1, {'usr/share/tpkg-tools/api-mismatch': 'refused'},
            ['tunix-system-api=0'])
    key = work / 'repo-private.pem'
    public = fixtures / 'repo.pem'
    subprocess.run(['openssl', 'genpkey', '-algorithm', 'ED25519', '-out', key], check=True)
    subprocess.run(['openssl', 'pkey', '-in', key, '-pubout', '-out', public], check=True)
    tpkg_repo.publish(fixtures / 'repo', key, [app1, app2, dependency])
    interface_fixtures(work, fixtures, key, package)
    split_file = 'usr/share/tpkg-layout/library'
    split_config = 'etc/tpkg-layout.conf'
    package('layout', 1, {split_file: 'original', split_config: 'vendor'})
    new_layout = package('layout', 2, {split_config: 'updated'}, ['liblayout1'])
    package('rename-old', 1, {'usr/share/tpkg-layout/renamed': 'old'})
    new_name = package('rename-new', 2, {'usr/share/tpkg-layout/renamed': 'new'},
                       provides=['rename-old'], replaces=['rename-old<0:2-0'])
    denied_layout = package('liblayout1', 1, {split_file: 'denied'},
                            breaks=['layout<0:2-0'], replaces_files=['layout<0:1-0'])
    library = package('liblayout1', 2, {split_file: 'moved'},
                      breaks=['layout<0:2-0'], replaces_files=['layout<0:2-0'])
    tpkg_repo.publish(fixtures / 'layout-denied', key, [new_layout, denied_layout])
    tpkg_repo.publish(fixtures / 'layout-upgrade', key, [new_layout, library, new_name])
    probe = (overlay / 'usr/bin/cap-bind').read_bytes()
    for version in (1, 2):
        artifact = package('profile-fixture', version, {'usr/bin/package-bind': probe + bytes([version])})
        tpkg_repo.publish(fixtures / f'profiles-{version}', key, [artifact])
    release = probe + b'local release'
    (fixtures / 'release').write_bytes(release)
    message = work / 'release-message'
    message.write_text('tunix-cap-release-v1\nlocal-release\n3\n/home/local-bind\n' +
                       hashlib.sha256(release).hexdigest() + '\n')
    subprocess.run(['openssl','pkeyutl','-sign','-rawin','-inkey',key,'-in',message,
                    '-out',fixtures / 'release.sig'], check=True)
    bad = fixtures / 'bad'
    bad.mkdir()
    shutil.copyfile(fixtures / 'repo/catalog.json', bad / 'catalog.json')
    (bad / 'catalog.sig').write_bytes(bytes(64))
    corrupt = fixtures / 'bad-object'
    shutil.copytree(fixtures / 'repo', corrupt)
    for artifact in (corrupt / 'objects').iterdir():
        with artifact.open('r+b') as stream:
            first = stream.read(1)
            stream.seek(0)
            stream.write(bytes([first[0] ^ 1]))

    (fixtures / 'install-test.sh').write_text("""set -eu
cd /usr/share/tpkg-test
capctl status | grep 'local-bind approved=2 live=2'
capctl verify local-bind
for i in 1 2 3 4 5 6 7 8; do
    capctl sync &
    job=$!
    profile-run local-bind | grep 'profiled non-root TCP/22 passed'
    wait "$job"
done
capctl edit local-bind /usr/bin/tpkg
capctl stage local-bind 0 1001 1001 6 22 /usr/share/tpkg-test/repo.pem && exit 32
capctl show local-bind | grep 'active=2 candidate=0'
capctl disable local-bind | grep 'active=0 candidate=0'
[ "$(tpkg owner /bin/sh)" = tunix-core ]
[ "$(tpkg owner /sbin/boot-e2fsck)" = tunix-core ]
[ "$(tpkg owner /usr/libexec/drivers/e1000e-drv)" = tunix-drivers-base ]
[ "$(tpkg owner /bin/ip)" = tunix-tools ]
[ "$(tpkg owner /usr/bin/tpkg)" = tpkg ]
tpkg unhold tunix-core && exit 9
tpkg remove local-ethernet
rm /etc/tunix/drivers/8086:10d3
tpkg remove tunix-drivers-base && exit 10
tpkg register registration.json && exit 11
/usr/bin/tpkg-smoke forget-image-inventory
tpkg register legacy-registration.json
[ "$(tpkg owner /bin/ip)" = tunix-base ]
tpkg migrate-base wrong-registration.json && exit 43
[ "$(tpkg owner /bin/ip)" = tunix-base ]
tpkg migrate-base registration.json
tpkg migrate-base registration.json && exit 44
[ "$(tpkg owner /bin/sh)" = tunix-core ]
[ "$(tpkg owner /usr/libexec/drivers/e1000e-drv)" = tunix-drivers-base ]
[ "$(tpkg owner /bin/ip)" = tunix-tools ]
ip link | grep 'lo'
tpkg add --replace tunix-drivers-base.tpkg || exit 45
tpkg add tools-api-mismatch-1.tpkg && exit 46
tpkg add --replace tunix-tools.tpkg
[ "$(cat /usr/share/tunix-tools-updated)" = 'updated tools' ]
[ "$(tpkg owner /bin/ip)" = tunix-tools ]
ip link | grep 'lo'
[ "$(tpkg owner /usr/bin/tpkg)" = tpkg ]
tpkg add --replace tpkg-1.tpkg
[ "$(tpkg info tpkg)" = 'tpkg 1-0' ]
tpkg add double-api-1.tpkg && exit 74
tpkg add low-1.tpkg high-1.tpkg
tpkg add range-test-1.tpkg && exit 71
tpkg add bare-test-1.tpkg && exit 72
tpkg add range-test-1.tpkg middle-1.tpkg
tpkg remove middle && exit 73
tpkg add other-api-2.tpkg
tpkg remove middle
tpkg remove other-api && exit 75
tpkg remove range-test
tpkg remove other-api
tpkg remove low
tpkg remove high
tpkg add app-1.tpkg && exit 2
tpkg add app-1.tpkg example-1.tpkg
[ "$(tpkg owner /usr/share/tpkg-app/value)" = app ]
[ "$(cat /usr/share/tpkg-app/alias)" = version1 ]
tpkg add collision-1.tpkg && exit 3
tpkg add foreign-1.tpkg && exit 7
tpkg remove example && exit 4
echo edited > /etc/tpkg-test.conf
tpkg install bad repo.pem app && exit 5
tpkg hold app
tpkg upgrade repo repo.pem
[ "$(cat /usr/share/tpkg-app/value)" = version1 ]
tpkg unhold app
tpkg upgrade --dry-run repo repo.pem
[ "$(cat /usr/share/tpkg-app/value)" = version1 ]
/usr/share/tpkg-app/probe --hold-probe /home/tpkg-continue > /home/tpkg-lease &
old=$!
for wait in 1 2 3 4 5; do
    grep -q 'old image running' /home/tpkg-lease && break
    tpkg-interrupt --wait-second
done
grep -q 'old image running' /home/tpkg-lease
tpkg upgrade repo repo.pem
[ "$(/usr/share/tpkg-app/probe --probe)" = 'native packaged ELF' ]
echo resume > /home/tpkg-continue
wait "$old"
grep -q 'old image resumed' /home/tpkg-lease
[ "$(cat /usr/share/tpkg-app/value)" = version2 ]
[ "$(cat /etc/tpkg-test.conf)" = edited ]
[ "$(cat /etc/tpkg-test.conf.tpkg-new)" = vendor2 ]
tpkg remove app
[ -f /etc/tpkg-test.conf ]
[ ! -e /etc/tpkg-test.conf.tpkg-new ]
tpkg purge app
[ ! -e /etc/tpkg-test.conf ]
tpkg remove example
tpkg install bad-object repo.pem app && exit 6
[ ! -e /usr/share/tpkg-app/value ]
tpkg install repo repo.pem app
[ "$(cat /usr/share/tpkg-example/value)" = library ]
[ "$(cat /usr/share/tpkg-app/value)" = version2 ]
tpkg autoremove
[ -f /usr/share/tpkg-example/value ]
tpkg remove app
tpkg autoremove
[ ! -e /usr/share/tpkg-example/value ]
tpkg purge app
tpkg install abi-initial repo.pem abi-app
tpkg add abi-shadow-1.tpkg && exit 49
tpkg add abi-unsupported-1.tpkg && exit 50
[ "$(tpkg-smoke call-consumer)" = 1 ]
tpkg upgrade abi-upgrade repo.pem
[ "$(tpkg-smoke call-consumer)" = 2 ]
for version in 3 4 5; do
    tpkg add --replace abi-lib-$version.tpkg && exit 48
    [ "$(tpkg-smoke call-consumer)" = 2 ]
done
tpkg upgrade abi-next repo.pem
[ "$(tpkg-smoke call-consumer)" = 5 ]
tpkg remove abi-app
tpkg remove abi-lib
echo "tpkg: compatible ELF update and coordinated ABI migration passed"
tpkg add layout-1.tpkg rename-old-1.tpkg
echo locally-edited > /etc/tpkg-layout.conf
tpkg upgrade layout-denied repo.pem && exit 41
[ "$(tpkg owner /usr/share/tpkg-layout/library)" = layout ]
[ "$(cat /usr/share/tpkg-layout/library)" = original ]
tpkg hold layout
tpkg install --dry-run layout-upgrade repo.pem liblayout1 && exit 42
tpkg unhold layout
tpkg upgrade layout-upgrade repo.pem
[ "$(tpkg owner /usr/share/tpkg-layout/library)" = liblayout1 ]
[ "$(cat /usr/share/tpkg-layout/library)" = moved ]
[ "$(tpkg owner /usr/share/tpkg-layout/renamed)" = rename-new ]
[ "$(cat /etc/tpkg-layout.conf)" = locally-edited ]
[ "$(cat /etc/tpkg-layout.conf.tpkg-new)" = updated ]
tpkg autoremove
[ "$(tpkg owner /usr/share/tpkg-layout/renamed)" = rename-new ]
tpkg purge layout
tpkg autoremove
[ ! -e /usr/share/tpkg-layout/library ]
tpkg remove rename-new
cp /usr/bin/cap-bind /home/local-bind
chmod 755 /home/local-bind
capctl create local-release /home/local-bind
capctl stage local-release 0 1001 1001 4 22 tcp6/22
capctl approve local-release 3
capctl trust-member local-release /home/local-bind repo.pem
cp release /home/local-bind
profile-run local-release && exit 33
capctl import-release local-release /home/local-bind bad/catalog.sig && exit 34
capctl import-release local-release /home/local-bind release.sig
profile-run local-release | grep 'profiled non-root TCP/22 passed'
capctl import-release local-release /home/local-bind release.sig && exit 35
capctl disable local-release
tpkg install profiles-1 repo.pem profile-fixture
capctl stage-package package-bind profile-fixture
capctl approve package-bind 5
profile-run package-bind | grep 'profiled non-root TCP/22 passed'
tpkg upgrade profiles-2 repo.pem
capctl status | grep 'package-bind approved=6 live=6'
profile-run package-bind | grep 'profiled non-root TCP/22 passed'
/usr/bin/tpkg-interrupt --replace profile-fixture-2.tpkg
tpkg repair
capctl status | grep 'package-bind approved=0 live=0'
profile-run package-bind && exit 36
tpkg remove profile-fixture
capctl edit local-bind /usr/bin/cap-bind
capctl stage local-bind 0 1001 1001 none 0 compat-view remote-auth -- --remote-probe
capctl approve local-bind 7
profile-run local-bind | grep 'remote authentication scope passed'
capctl disable local-bind
capctl stage local-bind 0 1001 1001 4 22 jit-code -- --revoke-probe
capctl approve local-bind 8
mkdir -p /home/cap-sv
echo '#!/bin/sh' > /home/cap-sv/run
echo 'exec /usr/bin/profile-run local-bind >> /home/cap-holder' >> /home/cap-sv/run
chmod 755 /home/cap-sv/run
/usr/libexec/tpkg-test/runsv /home/cap-sv &
holder=$!
for i in 1 2 3 4 5; do
    grep -q 'capability holder ready' /home/cap-holder && break
    tpkg-interrupt --wait-second
done
grep -q 'capability holder ready' /home/cap-holder
capctl disable local-bind
echo release > /home/cap-release
for i in 1 2 3 4 5; do
    grep -q 'live grant revoked' /home/cap-holder && break
    tpkg-interrupt --wait-second
done
/usr/libexec/tpkg-test/sv exit /home/cap-sv
wait "$holder"
grep 'live grant revoked' /home/cap-holder
capctl stage local-bind 0 1001 1001 4 22 -- --contended
capctl approve local-bind 9
jobs=''
for i in 1 2 3 4 5 6 7 8; do
    profile-run local-bind &
    jobs="$jobs $!"
done
capctl sync
for job in $jobs; do wait "$job"; done
capctl disable local-bind
echo 'concurrent capability launch and bind stress passed'
capctl stage local-bind 0 1001 1001 none 0 /usr/lib/libcap-fixture.so -- --late-module
capctl approve local-bind 10
profile-run local-bind > /home/cap-module-log &
late=$!
for i in 1 2 3 4 5; do
    grep -q 'late module client ready' /home/cap-module-log && break
    tpkg-interrupt --wait-second
done
grep -q 'late module client ready' /home/cap-module-log
cp /usr/lib/libcap-fixture.so /usr/lib/libcap-new.so
echo replaced >> /usr/lib/libcap-new.so
mv /usr/lib/libcap-fixture.so /usr/lib/libcap-old.so
mv /usr/lib/libcap-new.so /usr/lib/libcap-fixture.so
echo changed > /home/cap-module-replaced
for i in 1 2 3 4 5; do
    grep -q 'replacement module denied' /home/cap-module-log && break
    tpkg-interrupt --wait-second
done
grep -q 'replacement module denied' /home/cap-module-log
mv /usr/lib/libcap-old.so /usr/lib/libcap-fixture.so
echo restored > /home/cap-module-restored
wait "$late"
grep 'approved late module loaded' /home/cap-module-log
capctl disable local-bind
capctl create compat-reader /bin/compat-run
capctl stage compat-reader 0 1001 1001 none 0 compat-view -- /bin/sysctl -n kernel.ostype
capctl approve compat-reader 11
[ "$(profile-run compat-reader)" = Tunix ]
capctl disable compat-reader
/usr/bin/tpkg-interrupt
tpkg autoremove --dry-run
tpkg owner /usr/share/tpkg-interrupted/191 && exit 8
tpkg repair
tpkg repair
[ "$(tpkg owner /usr/share/tpkg-interrupted/191)" = interrupted ]
[ "$(cat /usr/share/tpkg-interrupted/000)" = replayed ]
[ "$(cat /usr/share/tpkg-interrupted/191)" = replayed ]
tpkg remove interrupted
echo 'tpkg: local and signed repository transactions passed'
""")

    (fixtures / 'cap-setup.sh').write_text("""set -eu
cd /usr/share/tpkg-test
tpkg add local-ethernet-previous.tpkg && exit 47
tpkg add local-ethernet-next.tpkg && exit 48
tpkg add local-ethernet.tpkg
mkdir -p /etc/tunix/driver-keys/nic /etc/tunix/drivers
cp *.der /etc/tunix/driver-keys/nic/
echo local-e1000e-drv > /etc/tunix/drivers/8086:10d3
cap-bind | grep "ordinary non-root bind denied"
capctl create local-bind /usr/bin/cap-bind
capctl stage local-bind 0 1001 1001 4 22 | grep 'candidate=1'
capctl stage local-bind 0 1001 1001 4 22 | grep 'candidate=2'
capctl approve local-bind 1 && exit 31
capctl approve local-bind 2 | grep 'active=2 candidate=0'
profile-run local-bind | grep 'profiled non-root TCP/22 passed'
echo 'capability profiles ready for reboot'
""")

    # Match the reviewed port install umask for the host-created fixture.
    fixtures.chmod(0o755)
    for path in fixtures.rglob('*'):
        if path.is_dir():
            path.chmod(0o755)


@contextmanager
def repository_server(work, overlay):
    fixtures = overlay / 'usr/share/tpkg-test'
    cert, key = work / 'https.pem', work / 'https.key'
    subprocess.run(['openssl', 'req', '-x509', '-newkey', 'rsa:2048', '-nodes', '-days', '2',
                    '-subj', '/CN=Tunix package fixture', '-addext', 'subjectAltName=IP:10.0.2.2',
                    '-keyout', key, '-out', cert], check=True, capture_output=True)
    ca = overlay / 'etc/ssl/certs/ca-certificates.crt'
    with ca.open('ab') as store:
        store.write(b'\n' + cert.read_bytes())

    class QuietHandler(SimpleHTTPRequestHandler):
        def log_message(self, *_):
            pass

    handler = partial(QuietHandler, directory=str(fixtures / 'repo'))
    with ThreadingHTTPServer(('127.0.0.1', 0), handler) as server:
        tls = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        tls.load_cert_chain(cert, key)
        server.socket = tls.wrap_socket(server.socket, server_side=True)
        script = fixtures / 'install-test.sh'
        script.write_text(script.read_text().replace(
            'tpkg install repo repo.pem app', f'tpkg install https://10.0.2.2:{server.server_port} repo.pem app'))
        thread = threading.Thread(target=server.serve_forever)
        thread.start()
        try:
            yield
        finally:
            server.shutdown()
            thread.join()


def exercise(qmp, serial):
    guest_command(qmp, serial, 'tpkg init-db',
                  f'tpkg: WAL database ready at {WAL_DB}')
    guest_command(qmp, serial, 'tpkg init-db',
                  f'tpkg: WAL database ready at {WAL_DB}')
    guest_command(qmp, serial, '/bin/sh /usr/share/tpkg-test/cap-setup.sh',
                  'capability profiles ready for reboot')
    text = guest_command(qmp, serial, '/usr/bin/tpkg-smoke', 'tpkg native prerequisites passed')
    if 'tpkg: WAL readers, checkpoint and process recovery passed' not in text:
        raise RuntimeError('tpkg WAL fixture did not finish')
    print('PASS: native POSIX locks, SQLite rollback/WAL, zstd/libarchive and libsolv')
    return text


def crash_point(qmp, serial):
    start = serial.stat().st_size
    Keyboard(qmp).type_text('/usr/bin/tpkg-smoke wal-crash\n')
    wait_for_output(serial, start, lambda text: 'tpkg: WAL ready for abrupt VM stop' in text)


def wait_for_output(serial, start, ready, process=None):
    deadline = time.monotonic() + 90
    text = ''
    while time.monotonic() < deadline and (process is None or process.poll() is None):
        if serial.exists():
            text = SGR.sub(b'', serial.read_bytes()[start:]).decode(errors='replace')
        if ready(text):
            return
        if 'tpkg fixture failure:' in text or '[panic]' in text:
            break
        time.sleep(.05)
    raise RuntimeError('tpkg guest output missing: ' + text[-3000:])


def verify(raw, *, checkpointed=False):
    with tempfile.TemporaryDirectory(prefix='tpkg-db-') as temp:
        database = Path(temp) / 'db'

        def dump(guest, host):
            subprocess.run(['debugfs', '-R', f'dump {guest} {host}', str(raw)],
                           check=True, capture_output=True)
            if not host.is_file():
                raise RuntimeError(f'Cannot extract {guest} from test image')

        if not checkpointed:
            dump(DATABASE, database)
            inspect(database, 2)
            database.unlink()
        dump(WAL_DB, database)
        # Read the main file first so the test proves the commit is only in WAL.
        inspect(database, 4 if checkpointed else 3, immutable=True)
        if not checkpointed:
            wal = database.with_name('db-wal')
            dump(WAL_DB + '-wal', wal)
            assert wal.stat().st_size > 32, 'missing WAL frames on crashed disk'
            inspect(database, 4)
            print('PASS: Linux SQLite recovered WAL from the crashed filesystem')
        else:
            print('PASS: host verified the database checkpointed by the rebooted Tunix guest')


def inspect(path, version, *, immutable=False):
    uri = path.as_uri() + ('?immutable=1' if immutable else '?mode=rw')
    with closing(sqlite3.connect(uri, uri=True)) as db:
        assert db.execute('PRAGMA integrity_check').fetchone() == ('ok',)
        assert db.execute('SELECT COUNT(*), MIN(version), MAX(version) FROM installed').fetchone() == (
            24, version, version)


def check_before_reboot(raw, disk, report):
    # Ext2 marks writable mounts dirty. Tunix expects a normal offline check
    # before readmitting the volume after power loss. Keep the crash copy intact.
    with tempfile.TemporaryDirectory(prefix='tpkg-fsck-') as temp:
        checked = shutil.copyfile(raw, Path(temp) / 'root.raw')
        result = subprocess.run(['e2fsck', '-fp', checked], capture_output=True)
        report.write_bytes(result.stdout + result.stderr)
        if result.returncode not in (0, 1):
            raise RuntimeError('Offline ext2 check failed before the WAL recovery boot')
        with checked.open('rb') as source, disk.open('r+b') as target:
            target.seek(2048 * 512)
            shutil.copyfileobj(source, target)


def reboot(command, qmp, qtest, serial, nic):
    # Reuse the checked crash disk with its original database and sidecars.
    serial = serial.with_suffix('.wal-reboot.serial')
    serial.unlink(missing_ok=True)
    qmp.unlink(missing_ok=True)
    qtest.unlink(missing_ok=True)
    command = command.copy()
    command[command.index('-serial') + 1] = f'file:{serial}'
    command[command.index('-trace') + 1] = f'enable=ide_bus_exec_cmd,file={serial.with_suffix(".trace")}'
    with serial.with_suffix('.stderr').open('w') as errors:
        process = subprocess.Popen(command, stdin=subprocess.DEVNULL, stdout=errors, stderr=errors)
        try:
            configure(qtest, True, ports=(3, 5) if nic else (5,))
            qmp_commands(qmp, [('cont', {})])
            wait_for_output(serial, 0, has_shell_prompt, process)
            assert "authenticated disk image /usr/libexec/drivers/local-e1000e-drv" in serial.read_text()
            guest_command(qmp, serial, '/usr/bin/tpkg-smoke wal-recover',
                          'tpkg: recovered WAL after abrupt VM stop')
            guest_command(qmp, serial, '/bin/sh /usr/share/tpkg-test/install-test.sh',
                          'tpkg: local and signed repository transactions passed')
        finally:
            if process.poll() is None:
                process.kill()
                process.wait(timeout=10)
