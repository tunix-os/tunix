# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Keep the cross sysroot out of libarchive's installed linker metadata."""
from pathlib import Path
import sys

lib = Path(sys.argv[1]) / 'usr/lib'
# libtool archives contain the complete build-time link line. Tunix uses
# the shared SONAME and the relocatable dependencies in libarchive.pc.
(lib / 'libarchive.la').unlink()
pc = lib / 'pkgconfig/libarchive.pc'
pc.write_text(pc.read_text().replace('-L' + sys.argv[2] + '/sysroot/usr/lib ', ''))
