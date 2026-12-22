// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

import QtQuick
import Tunix.System

ListView {
    id: spaces
    required property string output
    required property real room
    orientation: ListView.Horizontal
    boundsBehavior: Flickable.StopAtBounds
    clip: true
    spacing: Style.compact ? 2 : 4
    height: Style.buttonHeight
    width: Math.max(0, Math.min(room, contentWidth))
    highlightMoveDuration: 0
    highlightResizeDuration: 0
    currentIndex: available.selection
    model: OutputWorkspaces {
        id: available
        sourceModel: Desktop
        outputName: spaces.output
    }
    delegate: Button {
        required property string workspaceId
        required property string workspaceName
        required property bool selected
        required property bool canActivate
        required property bool urgent
        readonly property string identity: workspaceId
        label: workspaceName
        description: "Workspace " + workspaceName
        padding: 7
        width: Math.min(120, implicitWidth)
        solid: selected
        active: urgent
        subtle: !urgent
        enabled: canActivate
        onClicked: Desktop.activate(identity)
        onWheelStep: direction => available.step(direction)
    }
}
