#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Exercise the native LTO link, TLS/export boundaries and post-codegen audit."""
import ctypes
import os
from pathlib import Path
import subprocess
import tempfile
import sys

root = Path(__file__).resolve().parent.parent


def run(command, **options):
    return subprocess.run(command, cwd=root, text=True, capture_output=True, check=True, **options)


def check_gpr(*arguments, reject=None):
    """Check both the exit status and the expected diagnostic for rejected objects."""
    result = subprocess.run([sys.executable, 'tools/check_gpr.py', *arguments],
                            cwd=root, text=True, capture_output=True)
    if reject is None:
        assert result.returncode == 0, result.stderr
    else:
        assert result.returncode and reject in result.stderr, result


with tempfile.TemporaryDirectory(prefix='tunix-lto-') as temporary:
    work = Path(temporary)
    (work / 'flags').write_text('-O2 -g -ffreestanding -fPIE -flto -fno-fat-lto-objects\n')
    (work / 'value.c').write_text('__attribute__((visibility("hidden"))) int value(void) {return 17;}\n')
    (work / 'api.c').write_text('extern int value(void); __thread int state=3;\n'
                              'int query(void) {return value()+state++;}\n')
    for name in ['value', 'api']:
        run(['gcc', '-O2', '-fPIC', '-flto', '-fno-fat-lto-objects', '-c', str(work / (name+'.c')),
             '-o', str(work / (name+'.o'))])
    run(['gcc-ar', 'rcs', str(work / 'value.a'), str(work / 'value.o')])
    run(['python3', 'tools/lto_link.py', '--compiler', 'gcc', '--flags-file', str(work / 'flags'),
         '--', '-shared', '-z', 'shstk', '-o', str(work / 'library.so'),
         str(work / 'api.o'), str(work / 'value.a')])
    library = ctypes.CDLL(str(work / 'library.so'))
    assert library.query() == 20 and library.query() == 21
    symbols = run(['nm', '-D', str(work / 'library.so')]).stdout
    assert ' query' in symbols and ' value' not in symbols
    assert 'SHSTK' in run(['readelf', '-n', str(work / 'library.so')]).stdout

    for name, source in [('scalar', 'int scalar(int a) {return a*3+1;}'),
                         ('vector', 'void vector(void) {__asm__ volatile("pxor %xmm0,%xmm0");}'),
                         ('mask', 'void mask(void) {__asm__ volatile("kxorw %k0,%k0,%k0");}')]:
        (work / (name+'.c')).write_text(source+'\n')
        run(['gcc', '-O2', '-ffreestanding', '-mgeneral-regs-only', '-flto', '-c',
             str(work / (name+'.c')), '-o', str(work / (name+'.ir.o'))])
        check_gpr(work / (name+'.ir.o'), reject='Uncompiled LTO IR')
        run(['gcc', '-O2', '-mgeneral-regs-only', '-nostdlib', '-no-pie', '-flto=1',
             '-flinker-output=nolto-rel', '-r', str(work / (name+'.ir.o')),
             '-o', str(work / (name+'.native.o'))])
        check_gpr(work / (name+'.native.o'),
                  reject=None if name == 'scalar' else 'FP/SIMD instruction')

    # Admission runs before MOVBE is known to exist. The page scanner saves
    # only XMM0..3, so even a 128-bit VEX instruction is outside its contract.
    obj = work / 'cpu_policy.o'
    run(['gcc', '-x', 'assembler', '-c', '-', '-o', str(obj)],
        input='.text\n movbe (%rdi),%rax\n ret\n')
    check_gpr(obj, reject='before CPU admission')
    check_gpr(obj.rename(work / 'admitted.o'))

    leaf = work / 'pattern.o'
    unexpected = 'Unexpected state use in x86_page_pattern'
    for instruction, reason in [('pxor %xmm3,%xmm3', None), ('pxor %xmm4,%xmm4', unexpected),
                                ('vpxor %xmm0,%xmm0,%xmm0', unexpected), ('emms', unexpected),
                                ('call other', unexpected)]:
        run(['gcc', '-x', 'assembler', '-c', '-', '-o', str(leaf)],
            input=f'.text\nx86_page_pattern:\n ptest %xmm0,%xmm1\n {instruction}\n ret\n')
        check_gpr('--pattern-leaf', leaf, work / 'scalar.native.o', reject=reason)

    sys.path.insert(0, str(root / 'tools'))
    from build_profile import capture
    assert capture(work / 'images/disk.img')['user_lto'] is None
    (work / 'userspace').mkdir()
    (work / 'kernel').mkdir()
    (work / 'userspace/flags').write_text('-O2 -flto\n')
    (work / 'kernel/flags').write_text('-O2 KERNEL_LTO=0\n')
    profile = capture(work / 'images/disk.img')
    assert profile['user_lto'] is True and profile['kernel_lto'] is False

    # Query real Make configuration without building artifacts or launching QEMU.
    for options, expected in [([], 'userspace=0 kernel=0'),
        (['SELF_TESTS=0', 'SCHED_DEBUG=0', 'PERF_TESTS=1'], 'userspace=1 kernel=1'),
        (['PERF_TESTS=1', 'SELF_TESTS=1'], 'userspace=0 kernel=0'),
        (['LTO_DEFAULT=1'], 'userspace=1 kernel=1'),
        (['LTO_DEFAULT=1', 'USER_LTO=0'], 'userspace=0 kernel=1'),
        (['USER_LTO=1', 'KERNEL_LTO=0'], 'userspace=1 kernel=0')]:
        environment = {key: os.environ[key] for key in ['PATH', 'HOME', 'TMPDIR', 'LANG', 'LC_ALL']
                       if key in os.environ}
        result = run(['make', '--no-print-directory', '-s', 'lto-info']+options, env=environment)
        assert result.stdout.strip() == expected, (options, result.stdout)
    for invalid in ['2', '0 1', '']:
        result = subprocess.run(['make', '--no-print-directory', '-s', 'lto-info',
                                 'USER_LTO='+invalid], cwd=root, env=environment,
                                text=True, capture_output=True)
        assert result.returncode and 'USER_LTO must be auto, 0 or 1' in result.stderr
print('LTO: native archive/TLS/exports/CET, generated-code GPR audit and profile defaults passed')
