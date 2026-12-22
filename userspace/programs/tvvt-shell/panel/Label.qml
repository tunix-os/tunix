// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

import QtQuick

Text {
    // Window titles, interface names and workspace labels are untrusted text.
    textFormat: Text.PlainText
    elide: Text.ElideRight
    maximumLineCount: 1
    verticalAlignment: Text.AlignVCenter
    font.family: Style.family
    font.pixelSize: Math.max(8, Style.pixels - (Style.compact ? 2 : 1))
    font.weight: Font.Medium
    color: Style.ink
}
