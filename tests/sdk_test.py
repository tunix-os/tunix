#!/usr/bin/env python3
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
    builtin = subprocess.check_output([cc, '-print-file-name=include'], text=True).strip()
    assert Path(builtin).is_dir() and (Path(builtin) / 'stdarg.h').is_file()
    source = directory / 'main.c'
    source.write_text('#ifdef __linux__\n#error host target\n#endif\n'
                      '#include <stdio.h>\nint main(void) { puts("SDK"); return 0; }\n')
    environment = os.environ.copy()
    environment['CPATH'] = '/usr/include'
    environment['LIBRARY_PATH'] = '/usr/lib'
    headers = directory / 'headers.c'
    headers.write_text('''#include <fcntl.h>
#include <errno.h>
#include <wchar.h>
#include <utime.h>
#include <math.h>
#include <sys/statvfs.h>
#include <sys/utsname.h>
#include <tunix/fs_info.h>
#if F_GETFL != 3 || O_CLOEXEC != 0x80000 || AT_FDCWD != -100
#error native flags must be usable by preprocessor feature tests
#endif
_Static_assert(F_DUPFD_CLOEXEC == TU_F_DUPFD_CLOEXEC, "fcntl ABI");
_Static_assert(O_CREAT == TU_O_CREAT && O_SYNC == TU_O_SYNC, "open ABI");
_Static_assert(AT_SYMLINK_NOFOLLOW == TU_AT_SYMLINK_NOFOLLOW, "path ABI");
_Static_assert(sizeof(struct statvfs) == sizeof(struct tunix_fs_info), "filesystem ABI");
_Static_assert(sizeof(struct utsname) == sizeof(struct tunix_utsname), "identity ABI");
_Static_assert(sizeof(wchar_t) == 4, "native wide ABI");
int header_check(double x) { return isfinite(x) && EOPNOTSUPP == ENOTSUP; }
''')
    subprocess.run([cc, '-Werror', '-c', str(headers), '-o', str(directory / 'headers.o')], check=True)
    for flags, dynamic in (([], True), (['-static-pie'], False)):
        output = directory / ('dynamic' if dynamic else 'static')
        subprocess.run([cc, *flags, str(source), '-o', str(output)], check=True, env=environment)
        report = subprocess.check_output(['readelf', '-hlndW', str(output)], text=True)
        assert 'SHSTK' in report and 'DYN ' in report
        assert ('INTERP' in report) == dynamic
        if dynamic:
            assert '/lib/ld-tunix.so' in report and 'libc.so.1' in report
        assert 'libc.so.6' not in report and 'ld-linux' not in report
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
