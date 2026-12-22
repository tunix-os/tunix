# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Drop cross-build wrappers and make the installed SDK relocatable."""
from pathlib import Path
import re
import shutil
import sys


prefix = Path(sys.argv[1]) / 'usr'
sysroot = Path(sys.argv[2]) / 'sysroot'
# Cross Qt generates qmake/qtpaths scripts that invoke host binaries by
# absolute path. There are no native tools in this part of the cross build.
for directory in ('bin', 'libexec'):
    shutil.rmtree(prefix / directory)

# The upstream archive's group-writable module directory would conflict
# with folders independently installed by add-ons such as ShaderTools.
for path in prefix.rglob('*'):
    if not path.is_symlink() and path.is_dir():
        path.chmod(0o755)

for path in (prefix / 'mkspecs').rglob('*.pri'):
    contents = path.read_text()
    clean = re.sub(r'^PKG_CONFIG_EXECUTABLE = .*$', 'PKG_CONFIG_EXECUTABLE = pkg-config',
                   contents.replace(str(sysroot), ''), flags=re.MULTILINE)
    if contents != clean:
        path.write_text(clean)

# A downstream cross build supplies its own QT_HOST_PATH and toolchain.
cmake = prefix / 'lib/cmake'
for module, keys in (
    ('Qt6/Qt6Dependencies.cmake', ('__qt_platform_initial_qt_host_path',
                                  '__qt_platform_initial_qt_host_path_cmake_dir')),
    ('Qt6/qt.toolchain.cmake', ('__qt_initially_configured_toolchain_file',)),
    ('Qt6BuildInternals/QtBuildInternalsExtra.cmake', ('QT_SOURCE_TREE',)),
):
    path = cmake / module
    contents = path.read_text()
    for key in keys:
        contents, count = re.subn(r'(set\(' + key + r' ")[^"]*"', r'\1"', contents)
        if count != 1:
            raise ValueError('unexpected Qt CMake export: ' + key)
    path.write_text(contents)
