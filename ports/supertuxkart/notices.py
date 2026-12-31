# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Stage the notices for the game and libraries compiled into its executable."""
from pathlib import Path
import shutil
import sys


source, output = map(Path, sys.argv[1:])
output.mkdir(parents=True, exist_ok=True)
for destination, origin in {
    'COPYING': 'COPYING',
    'Bullet.txt': 'lib/bullet/LICENSE',
    'ENet.txt': 'lib/enet/LICENSE',
    'Irrlicht.txt': 'lib/irrlicht/doc/irrlicht-license.txt',
    'MojoAL.txt': 'lib/mojoal/LICENSE.txt',
    'SIMDe.txt': 'lib/simd_wrapper/simde/COPYING',
    'SheenBidi.txt': 'lib/sheenbidi/LICENSE',
    'Squish.txt': 'lib/libsquish/LICENSE.txt',
    'TinyGettext.md': 'lib/tinygettext/LICENSE.md',
}.items():
    shutil.copyfile(source / origin, output / destination)

# These vendored versions carry their licenses in the opening source comment.
for name, origin in (('AngelScript', 'lib/angelscript/include/angelscript.h'),
                     ('mcpp', 'lib/mcpp/main.c')):
    notice, end, _ = (source / origin).read_bytes().partition(b'*/')
    if not end or not notice.startswith(b'/*') or b'Copyright' not in notice:
        raise ValueError(f'Review the {name} notice in {origin}')
    (output / f'{name}.txt').write_bytes(notice + end + b'\n')
