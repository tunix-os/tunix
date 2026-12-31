# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Include per-directory asset credits in the package copyright file."""
from pathlib import Path
import re
import sys


data, output = map(Path, sys.argv[1:])
# Upstream uses mixed spellings, numbered notices and a legacy RTF credit.
# The file patterns in each notice apply relative to its own directory.
# Keep those paths even where two variants of a track share identical text.
notice = re.compile(r'licen[cs]es?\d*\.txt|music_license\.rtf', re.I)
with output.open('w', encoding='utf-8') as credits:
    for path in sorted(data.rglob('*')):
        if path.parent == data or not notice.fullmatch(path.name) or not path.is_file():
            continue
        text = path.read_text(encoding='utf-8-sig')
        if not text.strip() or '\0' in text:
            raise ValueError(f'Invalid asset credits in {path}')
        credits.write(f'--- {path.relative_to(data)} ---\n{text.rstrip()}\n\n')
