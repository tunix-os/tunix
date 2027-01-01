// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

import QtQuick
import Tunix.System
import Quickshell.Services.Mpris

// The ribbon owns one slot per persistent id. Moving it between zones only
// changes its position. Only a change of widget class replaces its delegate.
Item {
    id: cell
    required property var panel
    required property var spec
    required property string zone
    readonly property string kind: spec.type
    readonly property var info: Widgets.info(kind)
    readonly property var options: spec.settings ?? ({})
    readonly property bool upright: panel.vertical
    readonly property bool editing: LayoutStore.editing
    readonly property bool stackedClock: upright && kind === "clock" && !options.iconsOnly
    readonly property bool stretchy: options.stretch ?? (kind === "tasks" || kind === "spacer")
    readonly property bool present: {
        if (editing) return true;
        if (panel.span < (options.minWidth || 0)) return false;
        if (kind === "tray") return panel.services.tray.length > 0;
        if (kind === "notifications") return panel.services.notifications.length > 0;
        if (kind === "volume") return Sound.available;
        if (kind === "media") return panel.services.players.length > 0;
        return true;
    }
    readonly property int preferred: {
        const unit = Style.buttonHeight;
        if (kind === "separator") return editing ? 16 : 7;
        if (options.size) return Math.max(1, Math.min(panel.span, options.size));
        if (info.kind === "qml") return upright ? unit : Math.min(panel.span, info.width || 132);
        if (kind === "spacer") return editing || !stretchy ? unit : 0;
        if (kind === "tasks") return upright ? unit : 84;
        if (kind === "tray") return Math.max(unit, Math.min(Math.floor(panel.span * 0.1),
            unit * panel.services.tray.length));
        if (kind === "workspaces")
            return Math.max(unit, Math.min(panel.span * 0.22, custom.item?.implicitWidth || body.item?.extent || unit));
        if (stackedClock) return Math.ceil(unit * (options.showSeconds ? 2 : 1.5));
        if (upright) return unit;
        if (!options.iconsOnly && (kind === "cpu" || kind === "memory"))
            return kind === "cpu" ? 76 + 3 * Style.growth : 108 + 6 * Style.growth;
        return Math.max(unit, Math.min(panel.span, custom.item?.implicitWidth || body.item?.implicitWidth || unit));
    }
    visible: present
    clip: true

    // Keep the stock control until its replacement has initialized.
    // A separately rendered face retains the original shell click target.
    property var editor: null
    readonly property bool isolated: options.access !== undefined
    readonly property bool grouped: ["workspaces", "tray", "tasks"].includes(kind)
    readonly property bool overrideReady: custom.item?.ready ?? false
    Loader {
        id: custom
        anchors.fill: parent
        active: cell.present && (!!cell.editor || (!WidgetCatalog.recovery && (!!cell.options.qml || cell.info.kind === "qml")))
        enabled: !cell.isolated || cell.info.kind === "qml"
        z: cell.isolated && cell.grouped ? -1 : 1
        sourceComponent: LiveWidget { owner: cell; vertical: cell.upright }
    }
    Loader {
        id: body
        opacity: cell.overrideReady && !cell.grouped ? 0 : 1
        anchors.fill: parent
        active: cell.present && (cell.isolated || !cell.overrideReady) && (cell.info.kind !== "qml" || WidgetCatalog.recovery)
        sourceComponent: {
            switch (cell.kind) {
            case "workspaces": return workspaces;
            case "tasks": return running;
            case "tray": return tray;
            case "separator": return divider;
            case "spacer": return null;
            default: return action;
            }
        }
    }

    Component {
        id: running
        Item {
            readonly property bool banner: !cell.upright && width > 72
                && (!!Style.notice || !!cell.panel.services.latest)
            Tasks {
                anchors.fill: parent
                output: cell.panel.output
                vertical: cell.upright
                iconsOnly: cell.options.iconsOnly ?? false
                visible: !parent.banner
            }
            Button {
                anchors.fill: parent
                visible: parent.banner
                label: Style.notice || (cell.panel.services.latest ?
                        cell.panel.services.latest.appName + "    " + cell.panel.services.latest.summary : "")
                align: Qt.AlignLeft
                glyph: Style.notice ? Style.alert : Style.highlight
                icon: "bell"
                onClicked: cell.panel.toggle("session", this)
            }
        }
    }
    Component {
        id: workspaces
        Workspaces { output: cell.panel.output?.name ?? ""; vertical: cell.upright }
    }
    Component {
        id: tray
        Tray { panel: cell.panel; vertical: cell.upright }
    }
    Component { id: divider; Divider { ownerCell: cell } }
    Component { id: action; ActionWidget { ownerCell: cell } }
}
