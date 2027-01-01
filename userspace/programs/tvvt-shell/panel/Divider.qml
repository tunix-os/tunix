// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

import QtQuick
import Tunix.System
import Quickshell.Services.Mpris

Item {
    property var ownerCell: tvvt.cell
    Rectangle {
        anchors.centerIn: parent
        width: ownerCell.upright ? parent.width * 0.65 : 1
        height: ownerCell.upright ? 1 : parent.height * 0.65
        color: ownerCell.options.color || Style.line
    }
}
