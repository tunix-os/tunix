# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Host source workflow, exact artifact lockfiles and repository publishing."""

from contextlib import contextmanager
import fcntl
import json
import os
import shutil
from pathlib import Path
import tempfile

import ports
import tpkg
import tpkg_abi
import tpkg_repo

DEFAULT_CACHE = Path(os.environ.get('TPKG_CACHE_DIR') or (
    Path(os.environ.get('XDG_CACHE_HOME') or Path.home() / '.cache') / 'tunix/tpkg'))


def options(parser, *, features=False, recipes=False):
    parser.add_argument('--build-dir', type=Path, default=Path('build'))
    parser.add_argument('--sdk', type=Path)
    parser.add_argument('--cache-dir', type=Path, default=DEFAULT_CACHE)
    if features:
        parser.add_argument('--feature', action='append', default=[])
        parser.add_argument('-j', '--jobs', type=int)
    if recipes:
        parser.add_argument('--recipes', type=Path)


@contextmanager
def workspace(args, *, sdk=True):
    jobs = getattr(args, 'jobs', None)
    if jobs is not None:
        if jobs < 1:
            raise ValueError('jobs must be positive')
        flags = os.environ.get('MAKEFLAGS', '')
        if '--jobserver-auth' not in flags:
            os.environ['MAKEFLAGS'] = f'{flags} -j{jobs}'
    build = ports.Ports(args.build_dir, args.sdk, recipes=getattr(args, 'recipes', None),
                        cache=args.cache_dir, features=getattr(args, 'feature', ()))
    with (build.work / 'workflow.lock').open('a') as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        if sdk:
            with build.sdk.with_name(build.sdk.name + '.lock').open('a') as sdk_lock:
                fcntl.flock(sdk_lock, fcntl.LOCK_SH)
                if not (build.sdk / 'sdk.json').is_file():
                    raise ValueError('build the native SDK first: make sdk')
                yield build
        else:
            yield build


def artifact_record(manifest, checksum):
    return dict(name=manifest['name'], sha256=checksum, manifest=tpkg.key(manifest),
                source=manifest['source'], source_key=manifest['source_key'],
                patches=manifest['patches'], features=manifest.get('features', {}))


def runtime_sdk(build):
    sysroot = build.sdk / 'sysroot'
    paths = [f'lib/{name}' for name in tpkg_abi.RUNTIME_FILES] + ['usr/share/licenses/tunix-runtime']
    return {name: ports.digest(sysroot / name) for name in paths if (sysroot / name).exists()}


def write_lock(build, args):
    build.execute('runtime' if args.runtime_only else 'resolve', args.ports,
                  binary_only=args.binary_only, exact=args.exact)
    artifacts = []
    supplements = {}
    for name in build.runtime if args.runtime_only else build.order:
        choice = build.resolver.choices[name]
        manifest = choice.manifest
        if 'interfaces' not in manifest:
            # Old archives stay immutable. The lock and any signed catalog
            # published from it carry the derived contract separately.
            supplements[name] = choice.interface
        reference = build.cache.lookup('build', manifest['build_key'])
        if reference is not None:
            checksum, archive = reference
            entry = artifact_record(manifest, checksum)
            try:
                verify_archive(archive, entry)
            except (OSError, ValueError):
                # Different workspaces can produce different payloads with the
                # same inputs. Lock the bytes selected in this workspace.
                reference = None
        if reference is None:
            root = build.build / 'packages' / name / 'root'
            checksum = build.cache.publish(manifest, root, compatible=False)
            entry = artifact_record(manifest, checksum)
            verify_archive(build.cache.blob(checksum), entry)
        artifacts.append(entry)
    sdk = build.sdk_inputs()
    document = dict(version=1, target=sdk['target'], profile=sdk['profile'],
                    runtime_sdk=runtime_sdk(build),
                    requested=list(dict.fromkeys(build.binary_name(name) for name in args.ports)),
                    runtime=build.runtime, artifacts=artifacts)
    if supplements:
        document['interfaces'] = supplements
    # An explicit refresh writes and replaces the whole lockfile atomically.
    args.file.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.NamedTemporaryFile(dir=args.file.parent, delete=False) as temporary:
        temp = Path(temporary.name)
        try:
            temporary.write(tpkg.json_bytes(document))
            temporary.flush()
            os.fsync(temporary.fileno())
            temp.replace(args.file)
        finally:
            temp.unlink(missing_ok=True)


def read_lock(path):
    record = json.loads(path.read_bytes())
    if record.get('version') != 1:
        raise ValueError('unsupported tpkg lockfile version')
    lookup = {}
    for entry in record['artifacts']:
        name = entry['name']
        if (not tpkg.TOKEN.fullmatch(name) or name in lookup or
                not tpkg.SHA256.fullmatch(entry['sha256']) or
                not tpkg.SHA256.fullmatch(entry['manifest'])):
            raise ValueError('invalid lockfile artifact entry')
        lookup[name] = entry
    runtime = record['runtime']
    if (not isinstance(runtime, list) or len(set(runtime)) != len(runtime) or
            set(runtime) - lookup.keys() or set(record['requested']) - set(runtime)):
        raise ValueError('invalid runtime closure in lockfile')
    supplements = record.get('interfaces', {})
    if not isinstance(supplements, dict) or supplements.keys() - lookup.keys():
        raise ValueError('invalid compatibility supplement in lockfile')
    for interface in supplements.values():
        tpkg_abi.validate(interface)
    return record, lookup


def verify_archive(archive, entry):
    if tpkg.file_hash(archive) != entry['sha256']:
        raise ValueError('locked archive digest mismatch: ' + entry['name'])
    _, manifest = tpkg_repo.read_manifest(archive)
    if artifact_record(manifest, entry['sha256']) != entry:
        raise ValueError('locked archive provenance mismatch: ' + entry['name'])
    return manifest


def export_lock(path, cache, directory):
    """Publish the lock last so earlier snapshots stay usable during refresh."""
    directory.mkdir(parents=True, exist_ok=True)
    objects = directory / 'objects'
    objects.mkdir(exist_ok=True)
    with tempfile.TemporaryDirectory(dir=directory) as work:
        snapshot = Path(work) / 'snapshot'
        shutil.copyfile(path, snapshot)
        _, entries = read_lock(snapshot)
        for entry in entries.values():
            dest = objects / (entry['sha256'] + '.tpkg')
            if dest.is_file() and tpkg.file_hash(dest) == entry['sha256']:
                continue
            source = cache.blob(entry['sha256'])
            if not source.is_file():
                raise ValueError('missing locked package: ' + entry['name'])
            pending = Path(work) / 'pending'
            shutil.copyfile(source, pending)
            verify_archive(pending, entry)
            pending.replace(dest)
        snapshot.replace(directory / path.name)


def stage_lock(build, path, *, plan=False):
    record, lookup = read_lock(path)
    sdk = build.sdk_inputs()
    if (record['profile'] != sdk['profile'] or record['target'] != sdk['target'] or
            record['runtime_sdk'] != runtime_sdk(build)):
        raise ValueError('lockfile requires the matching SDK runtime and compiler profile')
    runtime = {}
    with tempfile.TemporaryDirectory(prefix='tpkg-locked-', dir=build.build) as temp:
        for name in record['runtime']:
            entry = lookup[name]
            archive = build.cache.blob(entry['sha256'])
            if not archive.is_file():
                raise ValueError('missing locked package: ' + name)
            destination = Path(temp) / name
            if plan:
                manifest = verify_archive(archive, entry)
            else:
                if tpkg.file_hash(archive) != entry['sha256']:
                    raise ValueError('locked archive digest mismatch: ' + name)
                destination.mkdir()
                manifest = tpkg.unpack(archive, destination,
                    lambda item: artifact_record(item, entry['sha256']) == entry, ports.inventory)
            if manifest['target'] != record['target']:
                raise ValueError('locked package target mismatch: ' + name)
            if name in record.get('interfaces', {}):
                if 'interfaces' in manifest:
                    raise ValueError('lockfile cannot override an archive interface')
                manifest['interfaces'] = record['interfaces'][name]
            runtime[name] = (manifest, destination / 'root')
        if plan:
            build.check_interfaces(runtime)
            for name in runtime:
                print(f"LOCKED   {name}  {lookup[name]['sha256']}")
            print(f'Package plan: LOCKED={len(runtime)}')
        else:
            build.assemble_payloads(runtime, record['requested'])


def add_commands(commands):
    index = commands.add_parser('index', help='import pre-existing .tpkg objects into the local cache index')
    index.add_argument('--cache-dir', type=Path, default=DEFAULT_CACHE)
    index.set_defaults(host_action='index')

    build = commands.add_parser('build', help='cross-build packages from reviewed source recipes')
    options(build, features=True, recipes=True)
    build.add_argument('ports', nargs='+')
    build.set_defaults(host_action='build')

    sources = commands.add_parser('ports', help='list and prepare pinned source recipes')
    source_commands = sources.add_subparsers(dest='sources_action', required=True)
    source_list = source_commands.add_parser('list')
    options(source_list, recipes=True)
    sync = source_commands.add_parser('sync', help='fetch and prepare selected pinned sources')
    options(sync, recipes=True)
    sync.add_argument('ports', nargs='+')
    plan = source_commands.add_parser('plan', help='explain reuse and misses without compiling')
    options(plan, features=True, recipes=True)
    plan.add_argument('--exact', action='store_true')
    plan.add_argument('--binary-only', action='store_true')
    plan.add_argument('ports', nargs='+')
    sources.set_defaults(host_action='ports')

    lock = commands.add_parser('lock', help='create or replay an exact artifact selection')
    lock_commands = lock.add_subparsers(dest='lock_action', required=True)
    create = lock_commands.add_parser('create')
    options(create, features=True, recipes=True)
    create.add_argument('--binary-only', action='store_true')
    create.add_argument('--exact', action='store_true', help='require exact build inputs')
    create.add_argument('--runtime-only', action='store_true', help='lock only the installable closure')
    create.add_argument('file', type=Path)
    create.add_argument('ports', nargs='+')
    export = lock_commands.add_parser('export', help='save an independent binary-only lock bundle')
    export.add_argument('--directory', type=Path, required=True)
    export.add_argument('--cache-dir', type=Path, default=DEFAULT_CACHE)
    export.add_argument('file', type=Path)
    show = lock_commands.add_parser('show')
    show.add_argument('file', type=Path)
    for name in ('stage', 'plan'):
        stage = lock_commands.add_parser(name)
        options(stage)
        stage.add_argument('file', type=Path)
    lock.set_defaults(host_action='lock')

    repo = commands.add_parser('repo', help='publish signed binary repositories')
    repo_commands = repo.add_subparsers(dest='repo_action', required=True)
    snapshot = repo_commands.add_parser('create')
    snapshot.add_argument('directory', type=Path)
    snapshot.add_argument('--key', type=Path, required=True)
    snapshot.add_argument('--cache-dir', type=Path, default=DEFAULT_CACHE)
    snapshot.add_argument('--lock', type=Path)
    snapshot.add_argument('archives', nargs='*', type=Path)
    repo.set_defaults(host_action='repo')


def run(args):
    if args.host_action == 'index':
        count = tpkg.Cache(args.cache_dir).index.refresh()
        print(f'Indexed {count} additional package archives')
    elif args.host_action == 'build':
        with workspace(args) as build:
            build.execute('build', args.ports)
    elif args.host_action == 'ports':
        with workspace(args, sdk=args.sources_action == 'plan') as build:
            if args.sources_action == 'list':
                for name in build.names():
                    print(name)
            elif args.sources_action == 'plan':
                build.execute('plan', args.ports, binary_only=args.binary_only, exact=args.exact)
            else:
                build.execute('fetch', args.ports)
    elif args.host_action == 'lock':
        if args.lock_action == 'export':
            export_lock(args.file, tpkg.Cache(args.cache_dir), args.directory)
        elif args.lock_action == 'show':
            print(json.dumps(read_lock(args.file)[0], indent=2, sort_keys=True))
        else:
            with workspace(args) as build:
                if args.lock_action == 'create':
                    write_lock(build, args)
                else:
                    stage_lock(build, args.file, plan=args.lock_action == 'plan')
    else:
        archives = args.archives
        supplements = {}
        if bool(archives) == bool(args.lock):
            raise ValueError('select either a lockfile or archive paths')
        if args.lock:
            record, lookup = read_lock(args.lock)
            cache = tpkg.Cache(args.cache_dir)
            archives = []
            for name in record['runtime']:
                entry = lookup[name]
                archive = cache.blob(entry['sha256'])
                verify_archive(archive, entry)
                archives.append(archive)
                if name in record.get('interfaces', {}):
                    supplements[entry['sha256']] = record['interfaces'][name]
        tpkg_repo.publish(args.directory, args.key, archives, supplements)
