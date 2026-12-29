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
import struct
import subprocess
import tempfile
import zlib

ROOT = Path(__file__).resolve().parents[2]
TESTS = ROOT / 'tests/firefox'
OCTANE = ('code-load', 'splay', 'pdfjs', 'typescript')


def run(*args, **kwargs):
    return subprocess.run(args, check=True, **kwargs)


def webgl_lists(webgl):
    """Select test lists in the disposable checkout, never edit the ESR tree."""
    selection = os.environ.get('FIREFOX_WEBGL_LISTS') or TESTS
    if selection != 'full':
        for major in (1, 2):
            shutil.copyfile(Path(selection) / f'webgl-{major}.txt', webgl / f'tunix-{major}.txt')
        return

    # This ESR predates the final Wasm Memory64 API. Keep all six upstream
    # operations and their expected values. A WebGL GLuint element offset
    # addresses the final bytes via the last 4 GiB view of the 16 GiB memory.
    # The additional Tunix case checks for truncation with a low-address guard.
    for path in sorted((webgl / 'conformance2/wasm').glob('*-16gb-wasm-memory.html')):
        text = path.read_text()
        if "index: 'i64'" not in text:
            continue
        old = next(line for line in text.splitlines() if "index: 'i64'" in line)
        if not old.startswith('let view = new Uint8Array(') or text.count(' = SIZE - ') != 1:
            raise ValueError(f'Review updated Memory64 test {path.name}')
        new = ("const memory = new WebAssembly.Memory({address: 'i64', initial: BigInt(SIZE / PAGE)});\n"
               "let view = new Uint8Array(memory.buffer, SIZE - 2 ** 32);")
        path.write_text(text.replace(' = SIZE - ', ' = view.length - ').replace(old, new))
        print(f'Using the shipping Memory64 constructor and view offset in {path.name}')
    # Keep upstream version filtering, including common tests run on both APIs.
    (webgl / 'tunix-1.txt').write_text('00_test_list.txt\n')
    (webgl / 'tunix-2.txt').write_text('00_test_list.txt\ntunix-memory64.html\ntunix-packed.html\n')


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


def packed_png():
    """Two 16-bit RGBA test texels, with unequal channels and half alpha."""
    def chunk(kind, data):
        return (struct.pack('>I', len(data)) + kind + data
                + struct.pack('>I', zlib.crc32(kind + data)))

    header = struct.pack('>IIBBBBB', 2, 1, 16, 6, 0, 0, 0)
    red, green, blue, r, g, b = (round(v * 65535 / 1023) for v in (1, 511, 1022, 521, 131, 997))
    pixels = struct.pack('>B8H', 0, red, green, blue, 65535, r, g, b, 32768)
    return (b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', header) + chunk(b'IDAT', zlib.compress(pixels))
            + chunk(b'IEND', b''))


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
    # Khronos origin-clean tests intentionally alternate 127.0.0.1 and
    # localhost. Keep the origins distinct while serving both on loopback.
    source = os.environ.get('FIREFOX_WEBGL_SOURCE') if desktop else None
    certificates(data, 'IP:127.0.0.1,DNS:localhost' if source else 'IP:127.0.0.1')
    for name in ('engine.js', 'wasm.js', 'compute.js', 'jit.js', 'bailout.js', 'debugger.js',
                 'concurrent.js', 'desktop.sh', 'audio.html', 'filter.html', 'scene.js', 'headless.sh'):
        shutil.copyfile(TESTS / name, data / name)
    shutil.copyfile(TESTS / 'desktop.html', output / 'usr/share/firefox-test.html')

    def helper(name, *args, install=bindir):
        install.mkdir(parents=True, exist_ok=True)
        run(cc, '-O2', '-Wall', '-Wextra', '-Werror', '-idirafter', str(includes),
            TESTS / (name + '.c'), '-L' + str(libs), '-Wl,-rpath-link,' + str(libs),
            *args, '-o', install / ('firefox-' + name))

    if source:
        # Only copy the upstream assets to the disposable test image.
        webgl = data / 'webgl'
        checkout = Path(source) / 'dom/canvas/test/webgl-conf/checkout'
        shutil.copytree(checkout, webgl)
        shutil.copyfile(TESTS / 'webgl.html', webgl / 'tunix.html')
        for name in ('memory64', 'packed'):
            shutil.copyfile(TESTS / f'webgl-{name}.html', webgl / f'tunix-{name}.html')
        (webgl / 'tunix-deep.png').write_bytes(packed_png())
        webgl_lists(webgl)
        page = output / 'usr/share/firefox-test.html'
        page.write_text(page.read_text().replace('/proof.html', '/webgl/tunix.html'))
        helper('peer', '-DFIREFOX_WEBGL_CTS', '-lssl', '-lcrypto')
    else:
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
