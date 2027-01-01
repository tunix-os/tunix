// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

import QtQuick
import Quickshell.Wayland

ListView {
    id: tasks
    property var output: tvvt.cell.panel.output
    property bool vertical: tvvt.vertical
    property bool iconsOnly: tvvt.settings.iconsOnly ?? false
    orientation: vertical ? ListView.Vertical : ListView.Horizontal
    boundsBehavior: Flickable.StopAtBounds
    clip: true
    spacing: Style.gap
    highlightMoveDuration: 0
    highlightResizeDuration: 0
    model: ToplevelManager.toplevels.values.filter(task => task && task.screens.includes(output))
    currentIndex: model.indexOf(ToplevelManager.activeToplevel)
    delegate: Button {
        id: item
        required property var modelData
        readonly property var task: modelData
        readonly property bool compact: tasks.vertical || tasks.iconsOnly
        width: compact ? height : Math.max(84, Math.min(204, (tasks.width + tasks.spacing)
                                    / Math.max(1, tasks.count) - tasks.spacing))
        padding: 8
        active: !!task?.activated
        icon: "window"
        glyph: active ? Style.highlight : Style.muted
        description: task?.title || task?.appId || "Window"
        label: compact ? "" : description
        align: compact ? Qt.AlignHCenter : Qt.AlignLeft
        ink: task?.minimized ? Style.muted : Style.ink
        buttons: Qt.LeftButton | Qt.MiddleButton | Qt.RightButton
        onClicked: button => {
            if (!task) return;
            if (button === Qt.MiddleButton) task.close();
            else if (button === Qt.RightButton) task.maximized = !task.maximized;
            else if (task.activated) task.minimized = true;
            else task.activate();
        }
        onWheelStep: direction => {
            if (tasks.count) tasks.positionViewAtIndex(
                Math.max(0, Math.min(tasks.count - 1, index + direction)), ListView.Center);
        }
        required property int index
        Rectangle {
            visible: item.active
            anchors.horizontalCenter: parent.horizontalCenter
            anchors.bottom: parent.bottom
            height: 2
            width: Math.min(parent.width * 0.4, 48)
            radius: 1
            color: Style.accent
        }
    }
}
