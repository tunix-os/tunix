#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Audit an exported SDK after relocation; never execute target programs here."""
import argparse
import json
import os
from pathlib import Path
import shutil
import subprocess
import tempfile

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--sdk', type=Path, required=True)
args = parser.parse_args()
with tempfile.TemporaryDirectory(prefix='tunix-sdk-') as temporary:
    directory = Path(temporary)
    sdk = directory / 'relocated'
    shutil.copytree(args.sdk, sdk, symlinks=True)
    cc = str(sdk / 'bin/x86_64-unknown-tunix-gcc')
    assert subprocess.check_output([cc, '-dumpmachine'], text=True).strip() == 'x86_64-unknown-tunix'
    assert subprocess.check_output([cc, '-print-sysroot'], text=True).strip() == str(sdk / 'sysroot')
    runtime_sections = subprocess.check_output(['readelf', '-SW', str(sdk / 'sysroot/usr/lib/libc.a')], text=True)
    assert '.gnu.lto_' not in runtime_sections, 'SDK runtime must expose a native ABI boundary'
    builtin = subprocess.check_output([cc, '-print-file-name=include'], text=True).strip()
    assert Path(builtin).is_dir() and (Path(builtin) / 'stdarg.h').is_file()
    source = directory / 'main.c'
    source.write_text('#ifdef __linux__\n#error host target\n#endif\n#if __STDC_HOSTED__ != 1\n#error SDK clients need builtin optimizations\n#endif\n'
                      '#include <stdio.h>\nint main(void) { puts("SDK"); return 0; }\n')
    (directory / 'CMakeLists.txt').write_text(
        'cmake_minimum_required(VERSION 3.20)\nproject(probe C)\n'
        'if(NOT UNIX OR NOT CMAKE_CROSSCOMPILING OR NOT CMAKE_SYSTEM_NAME STREQUAL "Tunix")\n'
        '  message(FATAL_ERROR "missing Tunix cross platform")\nendif()\nadd_executable(probe main.c)\n')
    obj = directory / 'cmake-obj'
    subprocess.run(['cmake', '-S', directory, '-B', obj, '-G', 'Unix Makefiles',
                    '-DCMAKE_TOOLCHAIN_FILE=' + str(sdk / 'cmake/tunix-toolchain.cmake')], check=True)
    subprocess.run(['cmake', '--build', obj], check=True)
    assert '/lib/ld-tunix.so' in subprocess.check_output(['readelf', '-lW', obj / 'probe'], text=True)
    environment = os.environ.copy()
    environment['CPATH'] = '/usr/include'
    environment['LIBRARY_PATH'] = '/usr/lib'
    # GCC's DejaGnu harness exports its in-tree compiler prefix. The SDK's
    # builtin-header query and the ensuing invocation must use the same host CC.
    environment['GCC_EXEC_PREFIX'] = str(directory / 'unrelated-compiler') + '/'
    headers = directory / 'headers.c'
    headers.write_text('''#include <fcntl.h>
#include <errno.h>
#include <wchar.h>
#include <utime.h>
#include <math.h>
#include <sys/statvfs.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/utsname.h>
#include <tunix/fs_info.h>
#include <tunix/login.h>
#include <tunix/user_service.h>
#ifdef TUNIX_ACCOUNT_EXEC_VERSION
#error Login clients must not implicitly depend on local account switching
#endif
#include <tunix/account_exec.h>
#ifdef TUNIX_SETTINGS_V1
#error Login and account launch clients must not implicitly depend on desktop settings
#endif
#include <tunix/system_settings.h>
#if F_GETFL != 3 || O_CLOEXEC != 0x80000 || AT_FDCWD != -100
#error native flags must be usable by preprocessor feature tests
#endif
#if UTIME_NOW != 1073741823 || UTIME_OMIT != 1073741822
#error native timestamp sentinels must be macros
#endif
_Static_assert(sizeof(struct itimerval) == sizeof(struct tunix_itimerval), "timer ABI");
_Static_assert(F_DUPFD_CLOEXEC == TU_F_DUPFD_CLOEXEC, "fcntl ABI");
_Static_assert(O_CREAT == TU_O_CREAT && O_SYNC == TU_O_SYNC, "open ABI");
_Static_assert(AT_SYMLINK_NOFOLLOW == TU_AT_SYMLINK_NOFOLLOW, "path ABI");
_Static_assert(sizeof(struct statvfs) == sizeof(struct tunix_fs_info), "filesystem ABI");
_Static_assert(sizeof(struct utsname) == sizeof(struct tunix_utsname), "identity ABI");
_Static_assert(sizeof(struct tunix_account_request) == 80, "account launch ABI");
_Static_assert(sizeof(struct tunix_account_review) == 136, "account review ABI");
_Static_assert(sizeof(struct tunix_account_approval) == 680, "account approval ABI");
_Static_assert(sizeof(struct tunix_desktop_review) == 40, "desktop review ABI");
_Static_assert(sizeof(struct tunix_settings_request) == 1424, "settings request ABI");
_Static_assert(sizeof(struct tunix_settings_reply) == 904, "settings reply ABI");
_Static_assert(sizeof(struct tunix_user_request) == 1888, "account IPC ABI");
_Static_assert(sizeof(struct tunix_user_reply) == 800, "account reply ABI");
_Static_assert(TU_USER_UNLOCK == 21 && TU_USER_EXEC == 22 && TU_USER_SUDO_CACHE == 23,
               "user-srv operation numbers");
_Static_assert(sizeof(wchar_t) == 4, "native wide ABI");
int header_check(double x) { return isfinite(x) && EOPNOTSUPP == ENOTSUP; }
''')
    subprocess.run([cc, '-Werror', '-c', str(headers), '-o', str(directory / 'headers.o')], check=True)
    for flags, dynamic in (([], True), (['-static-pie'], False)):
        output = directory / ('dynamic' if dynamic else 'static')
        # Match the link probes used by zstd and other upstream Makefiles.
        subprocess.run([cc, *flags, '-x', 'c', '-Werror', '-', '-lc', '-o', str(output)],
                       input=b'int main(void) { return 0; }\n', check=True, timeout=30)
        subprocess.run([cc, *flags, str(source), *(['-lc', '-lpthread', '-ldl'] if not dynamic else []),
                        '-o', str(output)], check=True, env=environment)
        report = subprocess.check_output(['readelf', '-hlndW', str(output)], text=True)
        assert 'SHSTK' in report and 'DYN ' in report
        assert ('INTERP' in report) == dynamic
        if dynamic:
            assert '/lib/ld-tunix.so' in report and 'libc.so.1' in report
        assert 'libc.so.6' not in report and 'ld-linux' not in report
    # A native port can link either device client without a host dependency.
    device = directory / 'device.c'
    device.write_text('#include <tunix/device_manager.h>\n'
                      'int main(void) { struct tunix_device_list l = {0}; '
                      'int status = tunix_device_snapshot(-1, &l); '
                      'tunix_device_list_free(&l); return status; }\n')
    for flags, dynamic in (([], True), (['-static-pie'], False)):
        output = directory / ('device-dynamic' if dynamic else 'device-static')
        subprocess.run([cc, *flags, device, '-ltunix-device', '-o', output], check=True)
        report = subprocess.check_output(['readelf', '-ldnW', output], text=True)
        assert 'SHSTK' in report and ('[libtunix-device.so.1]' in report) == dynamic
    # A fixed-width memcpy must compile to a load, not an out-of-line call.
    # Explicit freestanding callers can still opt out of those assumptions.
    tiny = directory / 'tiny.c'
    tiny.write_text('#include <string.h>\nunsigned load(const void* p) { unsigned n; memcpy(&n,p,4); return n; }\n')
    assembly = subprocess.check_output([cc, '-fno-lto', '-O2', '-S', str(tiny), '-o', '-'], text=True)
    assert 'call' not in assembly and 'memcpy' not in assembly
    variable = directory / 'variable.c'
    variable.write_text('#include <string.h>\nvoid* copy(void* d,const void* s,size_t n) { return memcpy(d,s,n); }\n')
    generic = subprocess.check_output([cc, '-fno-lto', '-O2', '-S', str(variable), '-o', '-'], text=True)
    assert 'memcpy' in generic, 'variable copies must retain runtime dispatch'
    assembly = subprocess.check_output([cc, '-fno-lto', '-ffreestanding', '-O2', '-S', str(tiny), '-o', '-'], text=True)
    assert 'memcpy' in assembly
    failed = subprocess.run([cc, '-L/usr/lib', str(source)], capture_output=True, text=True)
    assert failed.returncode and 'host include/library directory refused' in failed.stderr
    for library in ('m', 'stdc++'):
        for argument in ('-l' + library, '-Wl,-l' + library):
            failed = subprocess.run([cc, str(source), argument, '-o', str(directory / 'foreign')],
                                    capture_output=True, text=True)
            assert failed.returncode and 'no native library' in failed.stderr
    assert subprocess.check_output([cc, '-print-file-name=libstdc++.so'], text=True).strip() == 'libstdc++.so'
    alias = directory / 'aliases'
    subprocess.run([cc, str(source), '-Wl,-Bstatic', '-lpthread', '-Wl,-Bdynamic', '-ldl',
                    '-o', str(alias)], check=True)
    aliases = subprocess.check_output(['readelf', '-dW', str(alias)], text=True)
    assert aliases.count('[libc.so.1]') == 1
    assert not any(line.endswith(' malloc') for line in
                   subprocess.check_output(['nm', '--defined-only', str(alias)], text=True).splitlines())
    # Build-tree libraries precede SDK copies, and -l dependencies without a
    # SONAME must remain basenames rather than embedding the temporary path.
    local = directory / 'library.c'
    local.write_text('int answer(void) { return 42; }\n')
    subprocess.run([cc, '-shared', str(local), '-o', str(directory / 'libanswer.so')], check=True)
    local.write_text('int old_answer(void) { return 0; }\n')
    subprocess.run([cc, '-shared', str(local), '-o', str(sdk / 'sysroot/usr/lib/libanswer.so')], check=True)
    local.write_text('extern int answer(void); int main(void) { return answer() != 42; }\n')
    executable = directory / 'answer'
    subprocess.run([cc, str(local), '-L' + str(directory), '-lanswer', '-o', str(executable)], check=True)
    report = subprocess.check_output(['readelf', '-dW', str(executable)], text=True)
    assert '[libanswer.so]' in report and str(directory) not in report
    metadata = json.loads((sdk / 'sdk.json').read_text())
    original = metadata['compiler_version']
    metadata['compiler_version'] = 'different compiler'
    (sdk / 'sdk.json').write_text(json.dumps(metadata))
    failed = subprocess.run([cc, '-c', str(source)], capture_output=True, text=True)
    assert failed.returncode and 'compiler version differs' in failed.stderr
    metadata['compiler_version'] = original
    (sdk / 'sdk.json').write_text(json.dumps(metadata))
    obj = directory / 'partial.o'
    subprocess.run([cc, '-c', str(source), '-o', str(obj)], check=True)
    partial = directory / 'combined.o'
    subprocess.run([cc, '-r', str(obj), '-o', str(partial)], check=True)
    assert '_start' not in subprocess.check_output(['nm', str(partial)], text=True)
    linker = subprocess.check_output([cc, '-print-prog-name=ld'], text=True).strip()
    assert linker == str(sdk / 'bin/x86_64-unknown-tunix-ld')
    subprocess.run([linker, '-r', str(obj), '-o', str(partial)], check=True)
    assert '_start' not in subprocess.check_output(['nm', str(partial)], text=True)
    pc = sdk / 'sysroot/usr/lib/pkgconfig'
    pc.mkdir(parents=True)
    (pc / 'native-test.pc').write_text('prefix=/usr\nlibdir=${prefix}/lib\nName: native-test\n'
        'Description: native discovery\nVersion: 1\nLibs: -L${libdir} -lnative-test\n')
    output = subprocess.check_output([str(sdk / 'bin/x86_64-unknown-tunix-pkg-config'),
                                      '--libs', 'native-test'], text=True)
    import shlex
    assert '-L' + str(sdk / 'sysroot/usr/lib') in shlex.split(output)
print('PASS: relocated SDK, target identity, static/shared PIE, CET, partial links and isolated pkg-config')
