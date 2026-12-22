# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Install shared freedesktop SVG themes with one scalable master per name."""

import configparser
from pathlib import Path
import shutil
import subprocess
import sys


def install(source, destination, name):
    root = source / name
    target = destination / name
    original = configparser.RawConfigParser()
    original.read(root / 'index.theme')
    # Papirus-Dark inherits unchanged directories from Papirus. Keep aliases
    # inside each installed directory so no link depends on the build tree.
    icons = {}
    for directory in original.sections():
        if directory == 'Icon Theme' or '@2x' in directory:
            continue
        folder = (root / directory).resolve(strict=True)
        if not folder.is_relative_to(source):
            raise ValueError(f'directory escapes archive: {folder}')
        size = original.getint(directory, 'Size')
        for icon in sorted(folder.glob('*.svg')):
            if icon.name not in icons or size > icons[icon.name][0]:
                icons[icon.name] = size, directory, icon

    index = configparser.RawConfigParser()
    index.optionxform = str
    index['Icon Theme'] = dict(Name=name, Inherits='Papirus,Adwaita,hicolor'
                               if name == 'Papirus-Dark' else 'Adwaita,hicolor')
    files = {}
    for alias, (size, directory, icon) in sorted(icons.items()):
        # Both toolkits stop at the first theme containing a name. Compare
        # shared directories too so a small monochrome variant cannot hide
        # a larger full-color master. Inherit the winner when it is shared.
        if not icon.is_relative_to(root):
            continue
        path = icon.resolve(strict=True)
        if not path.is_relative_to(source):
            raise ValueError(f'icon escapes archive: {icon}')
        if directory not in index:
            (target / directory).mkdir(parents=True, exist_ok=True)
            index[directory] = dict(Context=original.get(directory, 'Context'), Size=str(size),
                                    Type='Scalable', MinSize='1', MaxSize='512')
        out = target / directory / alias
        key = directory, path
        if key in files:
            out.symlink_to(files[key])
        else:
            shutil.copyfile(path, out)
            files[key] = alias
    index['Icon Theme']['Directories'] = ','.join(index.sections()[1:])
    with (target / 'index.theme').open('w', encoding='utf-8') as stream:
        index.write(stream, space_around_delimiters=False)
    subprocess.run(['gtk-update-icon-cache', '-fi', target], check=True)


if __name__ == '__main__':
    for theme in ('Papirus', 'Papirus-Dark'):
        install(Path(sys.argv[1]).resolve(), Path(sys.argv[2]), theme)
