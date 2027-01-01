// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

import QtQuick
import Quickshell
import Quickshell.Wayland
import "Geometry.js" as Geometry

PanelWindow {
    id: editor
    required property var owner
    readonly property var drag: Studio.drag?.moving && Studio.drag.output === owner.name
            ? Studio.drag : null
    readonly property var drop: drag?.target
    screen: owner.modelData
    anchors { left: true; right: true; top: true; bottom: true }
    exclusionMode: ExclusionMode.Ignore
    color: "#51050813"
    WlrLayershell.layer: WlrLayer.Overlay
    WlrLayershell.namespace: "tvvt-edit"
    WlrLayershell.keyboardFocus: WlrKeyboardFocus.Exclusive
    FocusScope {
        id: scene
        anchors.fill: parent
        focus: true
        Keys.onPressed: event => {
            if (Studio.coding) {
                if (event.key === Qt.Key_Escape) Studio.coding = false;
                event.accepted = true;
                return;
            }
            const ctrl = event.modifiers & Qt.ControlModifier;
            const shift = event.modifiers & Qt.ShiftModifier;
            const k = event.key;
            if (k === Qt.Key_Escape) {
                if (Studio.drag) Studio.drag = null;
                else Studio.cancel();
            } else if (ctrl && ((k === Qt.Key_Z && shift) || k === Qt.Key_Y)) LayoutStore.redo();
            else if (ctrl && k === Qt.Key_Z) LayoutStore.undo();
            else if (ctrl && (k === Qt.Key_S || k === Qt.Key_Return)) Studio.done();
            else if (k === Qt.Key_Tab || k === Qt.Key_Backtab) Studio.cycle(shift || k === Qt.Key_Backtab);
            else if (k === Qt.Key_Delete) Studio.removeWidget();
            else if (ctrl && k === Qt.Key_F) Studio.show(editor.owner.name, "widgets");
            else if (k === Qt.Key_Left || k === Qt.Key_Right || k === Qt.Key_Up || k === Qt.Key_Down)
                Studio.nudge(k === Qt.Key_Left || k === Qt.Key_Up ? -1 : 1, k === Qt.Key_Up || k === Qt.Key_Down);
            else return;
            event.accepted = true;
        }
        MouseArea {
            anchors.fill: parent
            onClicked: {
                scene.forceActiveFocus();
                Studio.inspect(editor.owner.name, "", "", "desktop");
            }
        }
        Repeater {
            model: editor.owner.cards
            Item {
                id: tile
                required property var modelData
                readonly property var box: Geometry.placeCard(modelData, scene.width, scene.height)
                x: box.left
                y: box.top
                width: box.width
                height: box.height
                CardFace { anchors.fill: parent; spec: tile.modelData; preview: true }
                Rectangle {
                    anchors.fill: parent
                    radius: Math.max(9, Style.radius)
                    color: "transparent"
                    border.width: 2
                    border.color: Studio.selected === tile.modelData.id ? Style.accent : Style.line
                }
                Icon {
                    size: 18
                    ink: Style.highlight
                    name: "resize"
                    anchors { bottom: parent.bottom; right: parent.right; margins: 3 }
                }
                MouseArea {
                    anchors.fill: parent
                    acceptedButtons: Qt.LeftButton | Qt.RightButton
                    hoverEnabled: true
                    cursorShape: mouseX > width - 24 && mouseY > height - 24
                                 ? Qt.SizeFDiagCursor : Qt.OpenHandCursor
                    onPressed: mouse => {
                        const p = mapToItem(scene, mouse.x, mouse.y);
                        if (mouse.button === Qt.RightButton) {
                            Studio.inspect(editor.owner.name, "", tile.modelData.id, "widget");
                            Studio.coding = true;
                            return;
                        }
                        Studio.start(editor.owner, {
                            id:tile.modelData.id, type:tile.modelData.type,
                            width:tile.width, height:tile.height, left:tile.x, top:tile.y,
                            resize:mouse.x > width - 24 && mouse.y > height - 24,
                            dx:mouse.x, dy:mouse.y, source:editor.owner.name
                        }, p.x, p.y);
                    }
                    onPositionChanged: mouse => {
                        if (!pressed) return;
                        const p = mapToItem(scene, mouse.x, mouse.y);
                        Studio.move(p.x, p.y);
                    }
                    onReleased: Studio.finish()
                    onCanceled: Studio.drag = null
                }
            }
        }
        Repeater {
            model: editor.owner.bars
            EditorStrip {
                required property var modelData
                bar: modelData
                owner: editor.owner
                stage: scene
            }
        }

        Loader {
            anchors.fill: parent
            active: Studio.coding
            z: 50
            focus: active
            sourceComponent: Rectangle {
                color: "#b0050813"
                MouseArea { anchors.fill: parent; acceptedButtons: Qt.AllButtons; onWheel: e => e.accepted = true }
                Loader {
                    anchors.fill: parent
                    active: Studio.output === editor.owner.name && !!Studio.widget
                    focus: active
                    sourceComponent: SourceEditor {}
                }
            }
        }
        StudioPanel { anchors.fill: parent; owner: editor.owner }
        Rectangle {
            visible: !!editor.drop?.edge || editor.drop?.zone === "desktop"
            readonly property string edge: editor.drop?.edge ?? ""
            readonly property bool vertical: edge === "left" || edge === "right"
            x: edge ? (edge === "right" ? parent.width - width : 0) : editor.drop?.left ?? 0
            y: edge ? (edge === "bottom" ? parent.height - height : 0) : editor.drop?.top ?? 0
            width: edge ? (vertical ? 36 : parent.width) : editor.drop?.width ?? 0
            height: edge ? (vertical ? parent.height : 36) : editor.drop?.height ?? 0
            radius: edge ? 0 : 12
            color: Style.alpha(Style.accent, 0.2)
            border.color: Style.highlight
            border.width: 2
        }
        Rectangle {
            visible: !!editor.drag
            x: Math.max(0, Math.min(parent.width - width, (editor.drag?.x ?? 0) + 16))
            y: Math.max(0, Math.min(parent.height - height, (editor.drag?.y ?? 0) + 16))
            width: label.implicitWidth + 26
            height: label.implicitHeight + 18
            radius: 9
            color: editor.drop ? Style.accent : Style.raised
            Label {
                id: label
                anchors.centerIn: parent
                color: editor.drop ? Style.contrast : Style.ink
                text: !editor.drop ? "Drop on a panel" : editor.drop.edge
                    ? "Move panel to " + editor.drop.edge
                    : Widgets.info(editor.drag.data.type).title + "   /   " + editor.drop.zone
            }
        }
    }
}
