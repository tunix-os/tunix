// SPDX-License-Identifier: GPL-2.0-or-later
import QtQuick

Text {
    // Window titles, interface names and workspace labels are untrusted text.
    textFormat: Text.PlainText
    elide: Text.ElideRight
    maximumLineCount: 1
    verticalAlignment: Text.AlignVCenter
    font.family: Style.family
    font.pixelSize: Style.compact ? 12 : 13
    font.weight: Font.Medium
    color: Style.ink
}
