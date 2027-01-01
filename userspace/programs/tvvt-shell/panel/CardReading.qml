// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

import QtQuick
import Tunix.System
import Quickshell.Services.Mpris

Label {
    property var ownerCard: tvvt.cell
    text: ownerCard.info.kind === "qml" ? "QML" : ownerCard.info.desktop
        ? Widgets.reading(ownerCard.kind, ownerCard.options) : "Unavailable"
    maximumLineCount: ownerCard.kind === "note" ? Math.max(1, height / Style.pixels) : 1
    wrapMode: ownerCard.kind === "note" ? Text.Wrap : Text.NoWrap
    fontSizeMode: ownerCard.kind === "note" ? Text.FixedSize : Text.Fit
    minimumPixelSize: 8
    font.pixelSize: ownerCard.kind === "note" ? Style.pixels : Math.max(14, Math.floor(height * 0.88))
    font.weight: ownerCard.kind === "note" ? Font.Normal : Font.DemiBold
    color: ownerCard.options.color || Style.ink
}
