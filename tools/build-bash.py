#!/usr/bin/env python3
"""Configure/build the minimal native Bash port with Tunix-only target probes."""
import argparse
from contextlib import ExitStack
import fcntl
import hashlib
import os
from pathlib import Path
import shlex
import shutil
import subprocess
import tempfile


def run(command, **options):
    environment = dict(options.pop('env', os.environ))
    # Tunix's BUILD_DIR and other command-line make variables must not override
    # unrelated variables in upstream recursive Makefiles. Use our explicit jobs.
    for name in ('MAKEFLAGS', 'MFLAGS', 'MAKEOVERRIDES', 'MAKELEVEL'):
        environment.pop(name, None)
    subprocess.run(command, check=True, env=environment, **options)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--build-dir', type=Path, default=Path('build'))
    parser.add_argument('--cc', default='gcc')
    parser.add_argument('--host-cc', default='gcc')
    parser.add_argument('--ar', default='gcc-ar')
    parser.add_argument('--ranlib', default='gcc-ranlib')
    parser.add_argument('--configure-only', action='store_true')
    parser.add_argument('--jobs', type=int, default=8)
    parser.add_argument('--sdk', type=Path, help='use an exported native SDK in static mode')
    args = parser.parse_args()
    root = Path(__file__).resolve().parent.parent
    build = args.build_dir.resolve()
    ports = build / 'ports'
    ports.mkdir(parents=True, exist_ok=True)
    with ExitStack() as resources, (ports / 'bash-native.lock').open('w') as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        if args.sdk:
            sdk = args.sdk.resolve()
            sdk_lock = resources.enter_context(sdk.with_name(sdk.name + '.lock').open('a'))
            fcntl.flock(sdk_lock, fcntl.LOCK_SH)
        run(['python3', str(root / 'tools/prepare-bash.py'), '--build-dir', str(build)])
        patches = sorted((root / 'ports/bash/patches').glob('*.patch'))
        manifest = root / 'ports/bash/upstream.json'
        identity = hashlib.sha256(manifest.read_bytes() +
                                  b''.join(p.read_bytes() for p in patches)).hexdigest()
        source = ports / ('bash-native-src-' + identity[:12])
        stamp = source / '.tunix-port-manifest'
        if source.exists():
            if not stamp.is_file() or stamp.read_text().strip() != identity:
                raise RuntimeError(f'Preserve/move outdated or unrecognized port source: {source}')
        else:
            import json
            version = json.loads(manifest.read_text())['version']
            with tempfile.TemporaryDirectory(prefix='bash-port-', dir=ports) as temporary:
                tree = Path(temporary) / 'source'
                shutil.copytree(ports / f'bash-{version}-tunix', tree)
                for patch in patches:
                    run(['patch', '--batch', '--forward', '-p1', '-i', str(patch)], cwd=tree)
                (tree / stamp.name).write_text(identity + '\n')
                tree.rename(source)
        output = ports / 'bash-native-build'
        output.mkdir(exist_ok=True)
        # Upstream make does not track changes to our wrapper's CPU flags or
        # native headers. A changed build contract must invalidate every object.
        inputs = [build / 'userspace/flags', root / 'ports/bash/config.site',
                  root / 'tools/native-cc.py', Path(__file__).resolve()]
        inputs += sorted((root / 'userspace/include').rglob('*.h'))
        inputs += sorted((root / 'include/tunix').glob('*.h'))
        fingerprint = hashlib.sha256(identity.encode() + args.cc.encode() +
                                     args.ar.encode() + args.ranlib.encode())
        for path in inputs:
            fingerprint.update(path.read_bytes())
        if args.sdk:
            from ports import digest as tree_digest
            fingerprint.update(tree_digest(args.sdk.resolve()).encode())
        build_identity = fingerprint.hexdigest()
        build_stamp = output / '.tunix-build-manifest'
        if (output / 'Makefile').is_file() and (not build_stamp.is_file() or
                                               build_stamp.read_text().strip() != build_identity):
            # A different source path can retain older copied timestamps. Make
            # cannot infer that existing objects belong to a different patch set.
            run(['make', 'clean'], cwd=output)
        environment = os.environ.copy()
        environment['CC'] = shlex.join(['python3', str(root / 'tools/native-cc.py'),
                                       '--build-dir', str(build), '--cc', args.cc])
        if args.sdk:
            environment['CC'] = shlex.join([str(args.sdk.resolve() / 'bin/x86_64-unknown-tunix-gcc'), '-static-pie'])
        environment['AR'] = args.ar
        environment['RANLIB'] = args.ranlib
        # Build utilities use the target's C dialect, with host headers/runtime.
        # Bash's cross mode generates target signames at runtime.
        environment['CC_FOR_BUILD'] = args.host_cc + ' -std=gnu11'
        environment['CONFIG_SITE'] = str(root / 'ports/bash/config.site')
        triplet = subprocess.check_output(shlex.split(args.host_cc) + ['-dumpmachine'],
                                          text=True).strip()
        run([str(source / 'configure'), '--host=x86_64-unknown-tunix', '--build=' + triplet,
             '--enable-minimal-config', '--disable-nls', '--disable-multibyte',
             '--without-bash-malloc', '--prefix=/usr'], cwd=output, env=environment)
        build_stamp.write_text(build_identity + '\n')
        if not args.configure_only:
            run(['make', '-j' + str(args.jobs), 'bash'], cwd=output, env=environment)


if __name__ == '__main__':
    try:
        main()
    except (OSError, RuntimeError, subprocess.CalledProcessError) as error:
        raise SystemExit(f'Native Bash build failed: {error}')
