"""Build one mapped Qt resource, avoiding a per-icon root image install."""

import configparser
import os
from pathlib import Path
import struct
import subprocess
import sys
import xml.etree.ElementTree as ET


def compact(archive, destination):
    """Share identical SVG blobs across aliases and sizes.

    The pinned rcc emits a separate copy for every alias. Use Qt's version 1
    format explicitly (qtbase/src/tools/rcc/rcc.cpp, writeDataInfo and
    writeInitializer). Keep Qt's names, hashes, locales and directory tree
    intact. Only data offsets and their containing section offsets change.
    """
    raw = archive.read_bytes()
    header = struct.Struct('>4sIIII')
    magic, version, tree, start, names = header.unpack_from(raw)
    if (magic, version, start) != (b'qres', 1, header.size) or not start <= names <= tree <= len(raw):
        raise ValueError('unexpected Qt resource header')
    records = bytearray(raw[tree:])
    entry = struct.Struct('>IHII')
    integer = struct.Struct('>I')
    data = bytearray()
    offsets = {}
    for pos in range(0, len(records), entry.size):
        _, flags, _, old = entry.unpack_from(records, pos)
        if flags & 2:  # directory, last field indexes child records
            continue
        begin = start + old
        end = begin + integer.size + integer.unpack_from(raw, begin)[0]
        if end > names:
            raise ValueError('invalid Qt resource data offset')
        blob = raw[begin:end]
        offset = offsets.setdefault(blob, len(data))
        if offset == len(data):
            data.extend(blob)
        integer.pack_into(records, pos + entry.size - integer.size, offset)
    shift = names - start - len(data)
    with destination.open('wb') as out:
        out.write(header.pack(magic, version, tree - shift, start, names - shift))
        out.write(data)
        out.write(raw[names:tree])
        out.write(records)


def pack(source, destination, compiler):
    root = ET.Element('RCC')
    for theme in ('Papirus', 'Papirus-Dark'):
        icons = source / theme
        tree = ET.SubElement(root, 'qresource', prefix='/icons/' + theme)
        index = configparser.RawConfigParser()
        index.optionxform = str
        index.read(icons / 'index.theme')
        info = index['Icon Theme']
        # Papirus ships SVG at each logical size. Its @2x directory links
        # alias those very same scalable files. Qt rasterizes at the target
        # device pixel ratio. Include shared sizes under both names. Qt stops
        # searching parent themes as soon as *any* size matches the name.
        info.pop('ScaledDirectories', None)
        if theme == 'Papirus-Dark':
            info['Inherits'] = 'Papirus,hicolor'
        directories = []
        for directory in index.sections():
            if directory == 'Icon Theme':
                continue
            folder = (icons / directory).resolve(strict=True)
            if not folder.is_relative_to(source):
                raise ValueError(f'directory escapes archive: {folder}')
            if '@2x' in directory:
                index.remove_section(directory)
                continue
            directories.append(directory)
            for icon in sorted(folder.glob('*.svg')):
                file = icon.resolve(strict=True)
                if not file.is_relative_to(source):
                    raise ValueError(f'icon escapes archive: {icon}')
                ET.SubElement(tree, 'file', alias=directory + '/' + icon.name).text = str(file)
        info['Directories'] = ','.join(directories)
        manifest = Path.cwd() / (theme + '.theme')
        with manifest.open('w', encoding='utf-8') as stream:
            index.write(stream, space_around_delimiters=False)
        ET.SubElement(tree, 'file', alias='index.theme').text = str(manifest)

    ET.ElementTree(root).write('icons.qrc', encoding='utf-8')
    destination.parent.mkdir(parents=True, exist_ok=True)
    env = dict(os.environ, QT_RCC_SOURCE_DATE_OVERRIDE='1')
    archive = Path('icons.rcc')
    subprocess.run([compiler, '--binary', '--format-version', '1', '--compress-algo', 'zlib',
                    '--compress', '6', '--threshold', '5', '-o', archive, 'icons.qrc'],
                   check=True, env=env)
    compact(archive, destination)
    archive.unlink()


if __name__ == '__main__':
    pack(*map(Path, sys.argv[1:]))
