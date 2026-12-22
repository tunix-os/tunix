#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

set -eu
/usr/bin/qt-core
/usr/bin/qt-javascript
QV4_FORCE_INTERPRETER=1 /usr/bin/qt-javascript
if [ "${1-}" = egl ]; then
    startwayland --gpu -- /usr/bin/qt-gui egl
    startwayland --gpu -- /usr/bin/qt-quick egl
else
    startwayland -- /usr/bin/qt-gui
    startwayland -- /usr/bin/qt-quick
fi
echo qt6 Tunix qualification passed
