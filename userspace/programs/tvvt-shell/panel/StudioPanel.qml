// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

import QtQuick

// Lightweight overlay per screen. Only the selected screen loads a tool
// palette. Its position is ephemeral, independent of the desktop layout.
Item {
    id: dock
    required property var owner
    readonly property bool here: Studio.output === owner.name
    readonly property bool compact: width < 880
    readonly property real ceiling: Math.max(26, ...owner.bars
        .filter(b => b.edge === "top").map(b => b.actualY + b.height)) + 28
    readonly property var tools: [
        { pane:"widgets", icon:"add", label:"Widgets" },
        { pane:"panel", icon:"panel", label:"Panels" },
        { pane:"desktop", icon:"palette", label:"Desktop" },
        { pane:"layouts", icon:"grid", label:"Layouts" }
    ]
    opacity: Studio.drag?.moving ? 0.36 : 1
    Rectangle {
        id: toolbar
        anchors.horizontalCenter: parent.horizontalCenter
        y: Math.min(dock.ceiling, parent.height * 0.25)
        width: Math.min(parent.width - 16, strip.implicitWidth + 20)
        height: strip.implicitHeight + 18
        radius: 14
        color: Style.canvas
        border.color: Style.line
        MouseArea { anchors.fill: parent }
        Flickable {
            anchors { fill: parent; margins: 8 }
            clip: true
            contentWidth: strip.implicitWidth
            boundsBehavior: Flickable.StopAtBounds
            flickableDirection: Flickable.HorizontalFlick
            Row {
                id: strip
                spacing: 5
                component Tool: Button {
                    height: Math.max(36, Style.buttonHeight)
                    padding: 10
                    opacity: enabled ? 1 : 0.4
                    radius: 8
                    subtle: true
                }
                Repeater {
                    model: dock.tools
                    Tool {
                        required property var modelData
                        label: dock.compact ? "" : modelData.label
                        description: modelData.label
                        icon: modelData.icon
                        active: dock.here && Studio.pane === modelData.pane
                        onClicked: Studio.show(dock.owner.name, modelData.pane)
                    }
                }
                Rectangle { width: 1; height: 24; y: 6; color: Style.line }
                Tool {
                    icon: "undo"
                    description: "Undo  Ctrl+Z"
                    enabled: LayoutStore.canUndo
                    onClicked: LayoutStore.undo()
                }
                Tool {
                    icon: "redo"
                    description: "Redo  Ctrl+Shift+Z"
                    enabled: LayoutStore.canRedo
                    onClicked: LayoutStore.redo()
                }
                Tool {
                    label: dock.compact ? "" : "Cancel"
                    icon: "close"
                    description: "Cancel changes  Esc"
                    onClicked: Studio.cancel()
                }
                Tool {
                    label: "Done"
                    icon: "check"
                    description: "Save changes  Ctrl+S"
                    solid: true
                    enabled: !LayoutStore.conflict
                    onClicked: Studio.done()
                }
            }
        }
    }

    Rectangle {
        id: card
        property bool moved: false
        property int posX: 0
        property int posY: 0
        visible: dock.here && !!Studio.pane
        width: Math.min(380 + Style.growth * 7, parent.width - 24)
        height: Math.max(100, Math.min(parent.height - toolbar.y - toolbar.height -
                         (parent.height > 530 ? 134 : 38), Math.max(200, page.implicitHeight + 84)))
        x: moved ? Math.min(Math.max(posX, 0), parent.width - width)
                 : Math.min(parent.width - width - 12, Math.max(12, toolbar.x))
        y: moved ? Math.min(Math.max(posY, 0), parent.height - height)
                 : toolbar.y + toolbar.height + 14
        radius: 14
        color: Style.canvas
        border.color: Style.line
        MouseArea { anchors.fill: parent }
        Item {
            id: header
            x: 16
            width: parent.width - 32
            height: 52
            Icon { name: "move"; size: 16; ink: Style.muted; anchors.verticalCenter: parent.verticalCenter }
            Label {
                x: 27
                anchors.verticalCenter: parent.verticalCenter
                width: parent.width - 77
                text: Studio.pane === "widget" ? Widgets.info(Studio.widget?.type ?? "").title
                    : dock.tools.find(t => t.pane === Studio.pane)?.label ?? ""
                font.family: Style.launcherFamily
                font.pixelSize: Math.max(17, Style.pixels + 3)
                font.weight: Font.DemiBold
            }
            MouseArea {
                anchors.fill: parent
                cursorShape: Qt.SizeAllCursor
                property point anchor
                onPressed: mouse => anchor = Qt.point(mouse.x, mouse.y)
                onPositionChanged: mouse => {
                    if (!pressed) return;
                    card.posX = card.x + mouse.x - anchor.x;
                    card.posY = card.y + mouse.y - anchor.y;
                    card.moved = true;
                }
                onDoubleClicked: card.moved = false
            }
            Button {
                anchors { right: parent.right; verticalCenter: parent.verticalCenter }
                icon: "close"
                description: "Hide tools"
                subtle: true
                onClicked: Studio.pane = ""
            }
        }
        Rectangle { width: parent.width - 32; height: 1; y: header.height; x: 16; color: Style.line }
        Flickable {
            id: scroll
            anchors { fill: parent; margins: 16; topMargin: 66 }
            clip: true
            // Software Shape nodes may draw outside an ancestor's clip.
            // Confine the scrollable inspector to its viewport on Pixman.
            layer.enabled: contentHeight > height && GraphicsInfo.api === GraphicsInfo.Software
            contentHeight: page.implicitHeight
            boundsBehavior: Flickable.StopAtBounds
            flickableDirection: Flickable.VerticalFlick
            Loader {
                id: page
                width: scroll.width
                active: card.visible
                sourceComponent: Studio.pane === "widgets" ? pickerPage : configuration
                Component { id: pickerPage; WidgetPicker { owner: dock.owner } }
                Component { id: configuration; Inspector {} }
            }
            Connections {
                target: Studio
                function onPaneChanged() { scroll.contentY = 0; }
                function onSelectedChanged() { scroll.contentY = 0; }
            }
        }
        Rectangle {
            visible: scroll.contentHeight > scroll.height
            y: scroll.y + scroll.visibleArea.yPosition * scroll.height
            height: Math.max(8, scroll.visibleArea.heightRatio * scroll.height)
            width: 3
            x: parent.width - 8
            color: Style.muted
            radius: 2
        }
    }
    Rectangle {
        visible: dock.here && (!!LayoutStore.error || !!Studio.feedback || parent.height > 530)
        color: Style.canvas
        radius: 9
        border.color: LayoutStore.error ? Style.alert : Style.line
        width: Math.min(foot.implicitWidth + 32, parent.width - 28)
        height: foot.implicitHeight + 18
        anchors.horizontalCenter: parent.horizontalCenter
        y: Math.max(toolbar.y + toolbar.height, parent.height - height - 64)
        Label {
            id: foot
            anchors.centerIn: parent
            width: parent.width - 32
            horizontalAlignment: Text.AlignHCenter
            color: LayoutStore.error ? Style.alert : Style.ink
            text: LayoutStore.error || Studio.feedback || (Studio.drag?.moving ?
                "Release to place   ·   Esc to stop dragging" :
                "Drag to move   ·   Tab to select   ·   Arrows to adjust   ·   Ctrl+S to save")
        }
    }
}
