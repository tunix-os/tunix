# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Publish only the release driver public key into the kernel image."""
import argparse
import fcntl
from pathlib import Path

from sign_services import SPKI_PREFIX, openssl, private_file, write_if_changed


def publish(directory, public):
    directory.mkdir(parents=True, exist_ok=True)
    with (directory / 'lock').open('a+b') as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        if public:
            encoded = openssl('pkey', '-pubin', '-in', public, '-pubout', '-outform', 'DER')
        else:
            # A developer image can be built offline. Scope its development key
            # to this build directory and reuse it across compatible rebuilds.
            private = directory / 'development.pem'
            if not private.exists():
                write_if_changed(private, openssl('genpkey', '-algorithm', 'ED25519'), 0o600)
            private_file(private)
            encoded = openssl('pkey', '-in', private, '-pubout', '-outform', 'DER')
        if len(encoded) != 44 or not encoded.startswith(SPKI_PREFIX):
            raise ValueError('expected an Ed25519 driver public key')
        write_if_changed(directory / 'release.der', encoded)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('directory', type=Path)
    parser.add_argument('--public', type=Path)
    parser.add_argument('--release', action='store_true')
    args = parser.parse_args()
    if args.release and not args.public:
        parser.error('release builds require DRIVER_RELEASE_PUBLIC_KEY')
    publish(args.directory, args.public)
