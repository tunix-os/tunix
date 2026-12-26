#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors
"""Build the libc crate's Tunix module from the target SDK, never host headers."""

import hashlib
import json
import os
import re
import subprocess
from pathlib import Path


def generate(sysroot):
    clang = os.environ.get('CLANG', 'clang-22')
    resource = subprocess.check_output([clang, '-print-resource-dir'], text=True).strip()
    text = subprocess.check_output(
        [
            os.environ.get('BINDGEN', 'bindgen'),
            Path(__file__).with_name('libc.h'),
            '--use-core',
            '--formatter',
            'prettyplease',
            '--rust-target',
            '1.82',
            '--no-doc-comments',
            '--default-macro-constant-type',
            'signed',
            '--no-prepend-enum-name',
            '--allowlist-file',
            '.*/usr/include/([^/]+|sys/.*|net/.*|netinet/.*|arpa/.*)',
            '--allowlist-type',
            'tunix_winsize|tunix_fd_right',
            '--allowlist-var',
            'RS_.*',
            '--blocklist-type',
            'in6_addr|sigaction|epoll_event',
            '--allowlist-function',
            'tunix_(wait32|wake32|sync_usable_waits)',
            '--allowlist-function',
            'tunix_(channel_pair|shm_.*|service_(scope|listen|connect|accept))',
            '--allowlist-function',
            'tunix_((fd|device)_rights_(get|limit)|cap_(getmode|enter))',
            '--allowlist-var',
            'TUNIX_WAIT_.*|TU_RIGHT_.*|TU_SHM_SEAL_.*|TU_WAIT_MWAITX|TU_WAIT_WAITPKG',
            '--blocklist-function',
            'signal|pthread_create|atexit',
            '--',
            '-target',
            'x86_64-unknown-tunix',
            '-fno-builtin',
            '-nostdinc',
            '-isystem',
            sysroot / 'usr/include',
            '-isystem',
            resource + '/include',
            '-D__tunix__',
        ],
        text=True,
    )
    # Headers can export both a preprocessor macro and an enum for the same
    # flag. Require agreement, then select the Rust type consumed by libc APIs.
    seen = {}
    termios = (sysroot / 'usr/include/termios.h').read_text().split('#define TCSANOW')[0]
    controls = set(re.findall(r'^#define (\w+) TU_', termios, re.M))

    def constant(match):
        name, kind, value = match.groups()
        name = name.removeprefix('RS_')
        if name in seen:
            if seen[name] != value:
                raise ValueError(f'conflicting definitions for {name}')
            return ''
        seen[name] = value
        if kind.startswith('_bindgen_ty_'):
            kind = 'i32'
        if name in controls and (name.startswith('V') or name == 'NCCS'):
            kind = 'usize'
        elif name in controls or re.fullmatch(r'B[0-9]+', name):
            kind = 'u32'
        elif name.startswith(('S_I', 'INADDR_', 'IN_')):
            kind = 'u32'
        elif name.startswith('POLL'):
            kind = 'i16'
        elif name.startswith('TU_RIGHT_'):
            kind = 'u64'
        elif name.startswith('TU_SHM_SEAL_'):
            kind = 'u32'
        elif name.startswith(('FION', 'TIOC')):
            kind = 'u64'
        elif name in (
            'DT_UNKNOWN',
            'DT_FIFO',
            'DT_CHR',
            'DT_DIR',
            'DT_BLK',
            'DT_REG',
            'DT_LNK',
            'DT_SOCK',
            'DT_WHT',
        ):
            kind = 'u8'
        elif name in ('SIGSTKSZ', 'MINSIGSTKSZ', 'PTHREAD_STACK_MIN', 'FD_SETSIZE'):
            kind = 'usize'
        elif name in ('EPOLLET', 'SA_RESETHAND'):
            kind = 'i32'
            value = f'{value}u32 as i32'
        return f'pub const {name}: {kind} = {value};\n'

    text = re.sub(r'^pub const (\w+): (\w+) = (-?\d+);\n', constant, text, flags=re.M)
    # bindgen cannot infer Copy through the hand-written in6_addr.
    text = text.replace(
        '#[repr(C)]\npub struct sockaddr_in6 {',
        '#[repr(C)]\n#[derive(Copy, Clone, Debug)]\npub struct sockaddr_in6 {',
    )
    return Path(__file__).with_name('libc.rs').read_text() + '\n' + text


def publish(crate, name, data):
    file = crate / name
    if file.exists() and file.read_bytes() == data:
        return
    file.write_bytes(data)
    checksum = crate / '.cargo-checksum.json'
    meta = json.loads(checksum.read_text())
    meta['files'][name] = hashlib.sha256(data).hexdigest()
    checksum.write_text(json.dumps(meta, separators=(',', ':'), sort_keys=True))


def install(crate, bindings):
    lib = (crate / 'src/lib.rs').read_text()
    if 'mod tunix;' not in lib:
        marker = '    } else if #[cfg(unix)] {'
        if marker not in lib:
            raise ValueError(f'unknown libc crate layout: {crate}')
        lib = lib.replace(
            marker,
            """    } else if #[cfg(target_os = "tunix")] {
        mod primitives;
        pub use crate::primitives::*;
        mod tunix;
        pub use crate::tunix::*;
        prelude!();
"""
            + marker,
            1,
        )
    if 'mod new;' in lib and '#[cfg(not(target_os = "tunix"))]\nmod new;' not in lib:
        for name in ['mod new;', 'pub use new::*;']:
            lib = lib.replace(name, '#[cfg(not(target_os = "tunix"))]\n' + name)
    publish(crate, 'src/lib.rs', lib.encode())
    publish(crate, 'src/tunix.rs', bindings.encode())
