// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

import QtQuick
import Tunix.System

ListView {
    id: spaces
    property string output: tvvt.cell.panel.output?.name ?? ""
    property bool vertical: tvvt.vertical
    readonly property int extent: vertical ? contentHeight : contentWidth
    implicitWidth: extent
    orientation: vertical ? ListView.Vertical : ListView.Horizontal
    boundsBehavior: Flickable.StopAtBounds
    clip: true
    spacing: Style.compact ? 2 : 4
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
        width: spaces.vertical ? spaces.width : Math.min(120, implicitWidth)
        solid: selected
        active: urgent
        subtle: !urgent
        enabled: canActivate
        onClicked: Desktop.activate(identity)
        onWheelStep: direction => available.step(direction)
    }
}
