#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors
"""Prepare isolated Firefox test payloads from the normal binary packages.

Only the test peer's leaf key goes into a disposable image. An issuer is
created for each invocation. Trust is per test profile and never system-wide.
"""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
TESTS = ROOT / 'tests/firefox'
OCTANE = ('code-load', 'splay', 'pdfjs', 'typescript')


def run(*args, **kwargs):
    return subprocess.run(args, check=True, **kwargs)


def certificates(destination, identity='IP:127.0.0.1'):
    with tempfile.TemporaryDirectory(dir=destination.parent) as temp:
        work = Path(temp)
        request = ['openssl', 'req', '-newkey', 'rsa:2048', '-nodes']
        run(*request, '-x509', '-days', '2', '-subj', '/CN=Tunix disposable issuer',
            '-addext', 'basicConstraints=critical,CA:true',
            '-addext', 'keyUsage=critical,keyCertSign,cRLSign',
            '-out', 'issuer.crt', '-keyout', 'issuer.key', cwd=work, stderr=subprocess.PIPE)
        run(*request, '-new', '-subj', '/CN=127.0.0.1', '-out', 'site.csr',
            '-keyout', 'site.key', cwd=work, stderr=subprocess.PIPE)
        (work / 'ext').write_text(f'subjectAltName={identity}\n'
                                  'basicConstraints=critical,CA:false\n'
                                  'extendedKeyUsage=serverAuth\n')
        run('openssl', 'x509', '-req', '-days', '1', '-CA', 'issuer.crt',
            '-CAkey', 'issuer.key', '-extfile', 'ext', '-in', 'site.csr',
            '-out', 'site.crt', cwd=work)
        for name in ('site.key', 'site.crt', 'issuer.crt'):
            shutil.copyfile(work / name, destination / name)
            (destination / name).chmod(0o644)


def octane(source, output):
    """Copy unmodified workloads from the same ESR into the disposable guest."""
    out = output / 'usr/share/firefox-test/octane'
    out.mkdir()
    for name in ('base', *OCTANE, 'typescript-input', 'typescript-compiler'):
        shutil.copyfile(source / 'js/src/octane' / (name + '.js'), out / (name + '.js'))
    shutil.copyfile(TESTS / 'octane.js', out / 'run.js')
    (out / 'cases').write_text(''.join(name + '\n' for name in OCTANE))


def prepare(cc, packages, output, desktop):
    # The packages and the SDK stay immutable. Target fixture programs are
    # linked with the same native toolchain used by the ordinary SDK tests.
    includes = packages / 'usr/include'
    libs = packages / 'usr/lib'
    mozilla = libs / 'firefox-esr'
    data = output / 'usr/share/firefox-test'
    data.mkdir(parents=True)
    bindir = output / 'usr/bin'
    bindir.mkdir(parents=True)
    certificates(data)
    for name in ('engine.js', 'wasm.js', 'compute.js', 'jit.js', 'bailout.js', 'debugger.js',
                 'concurrent.js', 'desktop.sh', 'filter.html', 'headless.sh'):
        shutil.copyfile(TESTS / name, data / name)
    shutil.copyfile(TESTS / 'desktop.html', output / 'usr/share/firefox-test.html')

    def helper(name, *args, install=bindir):
        install.mkdir(parents=True, exist_ok=True)
        run(cc, '-O2', '-Wall', '-Wextra', '-Werror', '-idirafter', str(includes),
            TESTS / (name + '.c'), '-L' + str(libs), '-Wl,-rpath-link,' + str(libs),
            *args, '-o', install / ('firefox-' + name))

    helper('peer', '-lssl', '-lcrypto')
    if not desktop:
        helper('pixels', '-lpng')
        helper('loopback')
        helper('datagrams')
        helper('checkpoint')
        headers = packages / 'usr/share/firefox-esr-tests/include'
        helper('runtime', '-I' + str(headers / 'nss'), '-I' + str(headers / 'nspr'),
               '-DXP_UNIX', '-DXP_TUNIX', '-DNO_NSPR_10_SUPPORT', '-L' + str(mozilla),
               '-Wl,-rpath-link,' + str(mozilla), '-Wl,--enable-new-dtags,-rpath,$ORIGIN',
               '-lnspr4', '-lnss3', '-lssl3', install=output / 'usr/lib/firefox-esr')

    # Copy only into empty names. Even a test must not accidentally replace
    # an installed binary and then test a different program.
    for path in packages.rglob('*'):
        out = output / path.relative_to(packages)
        if path.is_symlink():
            out.symlink_to(os.readlink(path))
        elif path.is_dir():
            out.mkdir(exist_ok=True)
            shutil.copymode(path, out)
        else:
            os.link(path, out)
