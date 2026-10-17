#!/usr/bin/env python3
"""Configure/build the minimal native Bash port with Tunix-only target probes."""
import argparse
import fcntl
import hashlib
import os
from pathlib import Path
import shlex
import shutil
import subprocess
import tempfile


def run(command, **options):
    subprocess.run(command, check=True, **options)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--build-dir', type=Path, default=Path('build'))
    parser.add_argument('--cc', default='gcc')
    parser.add_argument('--host-cc', default='gcc')
    parser.add_argument('--configure-only', action='store_true')
    parser.add_argument('--jobs', type=int, default=8)
    args = parser.parse_args()
    root = Path(__file__).resolve().parent.parent
    build = args.build_dir.resolve()
    ports = build / 'ports'
    ports.mkdir(parents=True, exist_ok=True)
    with (ports / 'bash-native.lock').open('w') as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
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
        environment = os.environ.copy()
        environment['CC'] = shlex.join(['python3', str(root / 'tools/native-cc.py'),
                                       '--build-dir', str(build), '--cc', args.cc])
        # The build utilities must use the same C dialect as target configuration,
        # but host headers/runtime; Bash's cross mode generates target signames at runtime.
        environment['CC_FOR_BUILD'] = args.host_cc + ' -std=gnu11'
        environment['CONFIG_SITE'] = str(root / 'ports/bash/config.site')
        triplet = subprocess.check_output(shlex.split(args.host_cc) + ['-dumpmachine'],
                                          text=True).strip()
        run([str(source / 'configure'), '--host=x86_64-unknown-tunix', '--build=' + triplet,
             '--enable-minimal-config', '--disable-nls', '--disable-multibyte',
             '--without-bash-malloc', '--prefix=/usr'], cwd=output, env=environment)
        if not args.configure_only:
            run(['make', '-j' + str(args.jobs)], cwd=output, env=environment)


if __name__ == '__main__':
    try:
        main()
    except (OSError, RuntimeError, subprocess.CalledProcessError) as error:
        raise SystemExit(f'Native Bash build failed: {error}')
