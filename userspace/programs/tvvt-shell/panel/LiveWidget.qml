// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

import QtQuick

Item {
    id: slot
    required property var owner
    property bool vertical: false
    property bool desktop: false
    property bool testing: false
    readonly property var entry: owner.info
    readonly property var settings: testing ? owner.trial?.settings ?? ({}) : owner.options
    readonly property var pendingEditor: testing ? null : owner.editor
    readonly property string code: pendingEditor?.trial?.settings.qml ?? settings.qml ?? ""
    readonly property string file: entry.source ?? "/usr/share/tvvt-shell/main.qml"
    readonly property bool isolated: !pendingEditor && settings.access !== undefined
    readonly property var dataModel: ({
        value: Widgets.reading(entry.type, settings),
        title: entry.title, desktop, vertical, settings,
        options: WidgetCatalog.resolve(entry.options ?? [], settings.custom ?? {}),
        accent: String(Style.accent), ink: String(Style.ink), raised: String(Style.raised),
        muted: String(Style.muted), canvas: String(Style.canvas), contrast: String(Style.contrast),
        family: Style.family, pixels: Style.pixels
    })
    // Keep object references out of the optional helper's serialized model.
    readonly property var tvvt: Object.assign({cell: owner}, dataModel)
    readonly property bool ready: renderer.item?.ready ?? false
    readonly property string error: renderer.item?.error ?? ""
    implicitWidth: renderer.item?.implicitWidth ?? 0
    Loader {
        id: renderer
        anchors.fill: parent
        sourceComponent: slot.isolated ? separate : direct
    }
    Component {
        id: separate
        WidgetView {
            source: slot.file
            code: slot.code
            access: slot.settings.access ?? 0
            revision: slot.entry.revision ?? 0
            model: slot.dataModel
        }
    }
    Component {
        id: direct
        ShellContent {
            property bool ready: false
            property string error: ""
            readonly property int revision: slot.entry.revision ?? 0
            readonly property string source: slot.file
            readonly property string code: slot.code
            readonly property var editing: slot.pendingEditor
            onRevisionChanged: Qt.callLater(refresh)
            onCodeChanged: Qt.callLater(refresh)
            onSourceChanged: Qt.callLater(refresh)
            onEditingChanged: if (editing) Qt.callLater(refresh)
            Component.onCompleted: Qt.callLater(refresh)
            // A failed file replacement leaves the last working item alive.
            // An editor trial runs here, so successful Apply does not run
            // Component.onCompleted a second time on this output.
            property string published: ""
            property string origin: ""
            property int generation: -1
            function refresh() {
                if (!source || slot.isolated) return;
                if (code === published && source === origin && revision === generation) {
                    error = "";
                } else {
                    error = replace(code, source, slot);
                    if (!error) {
                        published = code;
                        origin = source;
                        generation = revision;
                        ready = true;
                    }
                }
                if (editing) editing.result(error);
            }
        }
    }
    Button {
        visible: !slot.ready || !!slot.error
        height: Math.min(implicitHeight, parent.height)
        width: slot.ready ? height : parent.width
        anchors.right: parent.right
        anchors.verticalCenter: parent.verticalCenter
        icon: slot.error ? "missing" : "time"
        label: slot.vertical || slot.ready ? "" : slot.error || slot.entry.title
        glyph: slot.error ? Style.alert : Style.highlight
        description: slot.error || slot.entry.title
        onClicked: {
            if (slot.isolated) renderer.item.retry();
            else renderer.item.refresh();
        }
    }
}
