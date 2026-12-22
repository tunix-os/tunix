#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Remove artifacts only within the repository's build directory."""
from pathlib import Path
import shutil
import sys

repo = Path(__file__).resolve().parent.parent
target = Path(sys.argv[1])

# Resolve the destination before validating its scope. A path containing
# parent traversals or symlink components must still stay under build/.
resolved = target.resolve()
build = repo / "build"
if resolved != build and build not in resolved.parents:
    raise SystemExit("Refusing to clean outside the repository build/ directory")
if target.is_symlink():
    target.unlink()
elif target.exists():
    shutil.rmtree(target)
