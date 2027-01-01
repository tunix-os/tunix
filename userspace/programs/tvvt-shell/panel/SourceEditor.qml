// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

import QtQuick
import "Layout.js" as Draft

// Attach a shell edit to the actual instance on this output. Only the
// separate-process option needs a hidden, offscreen test renderer.
Item {
    id: editor
    readonly property var original: Studio.widget
    readonly property var entry: Widgets.info(original.type)
    readonly property var saved: original.settings ?? ({})
    readonly property bool installed: entry.kind === "qml"
    readonly property var info: entry
    readonly property int prior: saved.access ?? -1
    property int access: prior
    property var trial: null
    property bool confirming: false
    property string error: ""
    property var target: null
    readonly property string isolatedTemplate: 'import QtQuick\n\nRectangle {\n    color: tvvt.raised\n    Text { anchors.centerIn: parent; text: tvvt.value || tvvt.title; color: tvvt.ink }\n}\n'
    property string initial: ""

    function release() {
        if (target && target.editor === editor) target.editor = null;
        target = null;
        trial = null;
    }
    Component.onDestruction: release()
    function save(options) {
        const key = original.id;
        if (Studio.change(d => {
            const item = Draft.find(d, key).item;
            item.settings = options;
        })) {
            // Ribbon.sync is normally deferred. Hand the committed spec to
            // this live slot before detaching the trial, or its loader would
            // unload and immediately initialize the exact same QML again.
            // Desktop cards already bind their spec directly to the layout.
            if (target && !Studio.onDesk) target.spec = Studio.widget;
            Studio.coding = false;
        } else {
            release();
            error = LayoutStore.error || "Could not update the layout.";
        }
    }

    function reset() {
        const options = Object.assign({}, saved);
        delete options.qml;
        // Restoring the installed package must not elevate a helper.
        if (!installed) delete options.access;
        save(options);
    }

    function apply() {
        if (trial || !code.text.trim()) return;
        error = "";
        const more = prior >= 0 && (access < 0 || (prior !== 4 && (access === 4 || (access & ~prior))));
        if (more && !confirming) {
            confirming = true;
            return;
        }
        confirming = false;
        const options = Object.assign({}, saved, {qml: code.text});
        if (access >= 0) options.access = access;
        else delete options.access;
        trial = Object.assign({}, original, {settings: options});
        if (access >= 0) return;
        target = Studio.onDesk
            ? Studio.host.cardWindows.find(w => w.modelData === original.id)?.face
            : Studio.host.bars.find(b => b.modelData === Studio.panelId)?.ribbon.ordered
                .find(c => c.spec.id === original.id);
        if (target) target.editor = editor;
        else result("This widget is no longer on the selected output.");
    }

    function result(message) {
        if (!trial) return;
        if (message) {
            error = message;
            release();
        } else {
            save(trial.settings);
        }
    }

    Component.onCompleted: {
        initial = WidgetCatalog.sourceText(original.type, Studio.onDesk);
        code.text = saved.qml ?? initial;
        code.forceActiveFocus();
    }

    Rectangle {
        anchors.centerIn: parent
        width: Math.min(900, parent.width - 24)
        height: Math.min(710, parent.height - 24)
        color: Style.canvas
        border.color: Style.line
        radius: 12
        Column {
            anchors.fill: parent
            anchors.margins: 18
            spacing: 10
            Label {
                width: parent.width
                text: "Edit this widget…    /    " + editor.entry.title
                font.pixelSize: 18
            }
            Label {
                width: parent.width
                color: Style.muted
                text: editor.installed ? "Local copy of main.qml  ·  Only this instance changes."
                    : "Local copy of the shipped widget  ·  Only this instance changes."
            }
            Rectangle {
                width: parent.width
                height: Math.max(70, parent.height - 222 - 2 * Style.growth
                                 - 2 * (Style.buttonHeight - 24) - (notice.height - 42))
                color: Style.raised
                radius: 6
                Flickable {
                    id: scroll
                    anchors.fill: parent
                    anchors.margins: 10
                    clip: true
                    contentWidth: width
                    contentHeight: code.height
                    boundsBehavior: Flickable.StopAtBounds
                    TextEdit {
                        id: code
                        width: scroll.width
                        height: Math.max(scroll.height, contentHeight)
                        color: Style.ink
                        selectionColor: Style.accent
                        selectedTextColor: Style.contrast
                        font.family: Style.launcherFamily
                        font.pixelSize: Style.pixels
                        textFormat: TextEdit.PlainText
                        wrapMode: TextEdit.Wrap
                        selectByMouse: true
                        readOnly: !!editor.trial
                        onTextChanged: { editor.confirming = false; editor.error = ""; }
                        onCursorRectangleChanged: {
                            const rect = cursorRectangle;
                            if (rect.y < scroll.contentY) scroll.contentY = rect.y;
                            else if (rect.y + rect.height > scroll.contentY + scroll.height)
                                scroll.contentY = rect.y + rect.height - scroll.height;
                        }
                        Keys.onPressed: event => {
                            if (event.key === Qt.Key_Escape) Studio.coding = false;
                            else if ((event.modifiers & Qt.ControlModifier) &&
                                    (event.key === Qt.Key_Return || event.key === Qt.Key_S)) {
                                if (!event.isAutoRepeat) editor.apply();
                            }
                            else return;
                            event.accepted = true;
                        }
                    }
                }
            }
            Row {
                spacing: 8
                enabled: !editor.trial
                Button {
                    label: "Run separately"
                    solid: editor.access >= 0
                    onClicked: {
                        editor.confirming = false;
                        editor.access = solid ? -1 : 0;
                        if (!editor.installed && !editor.saved.qml) {
                            if (editor.access >= 0 && code.text === editor.initial)
                                code.text = editor.isolatedTemplate;
                            else if (editor.access < 0 && code.text === editor.isolatedTemplate)
                                code.text = editor.initial;
                        }
                    }
                }
                Repeater {
                    model: ["Network", "File writes", "Full user access"]
                    Button {
                        required property int index
                        required property string modelData
                        visible: editor.access >= 0
                        label: modelData
                        solid: index === 2 ? editor.access === 4
                            : editor.access !== 4 && !!(editor.access & (1 << index))
                        onClicked: {
                            editor.confirming = false;
                            editor.access = index === 2 ? (solid ? 0 : 4)
                                : (editor.access === 4 ? 0 : editor.access) ^ (1 << index);
                        }
                    }
                }
            }
            Label {
                width: parent.width
                id: notice
                height: Math.max(42, 2 * (Style.pixels + 5))
                maximumLineCount: 2
                wrapMode: Text.Wrap
                color: editor.error ? Style.alert : editor.confirming ? Style.highlight : Style.ink
                textFormat: Text.PlainText
                text: editor.error || (editor.trial ? "Checking widget…"
                    : (editor.confirming ? "Allow this code to run?  " : "") +
                    (editor.access < 0 ? "Runs in Quickshell with your desktop shell’s permissions."
                    : editor.access === 4 ? "Runs as your account, including files, network and programs."
                    : "Can read files and load code" + (editor.access & 1 ? ", use the network" : "")
                      + (editor.access & 2 ? ", write files" : "") + ".") +
                    "  Apply runs code immediately. Only run code you trust.")
            }
            Row {
                spacing: 10
                Button { label: "Cancel"; onClicked: Studio.coding = false }
                Button {
                    visible: !!editor.saved.qml
                    label: "Restore original"
                    enabled: !editor.trial
                    onClicked: editor.reset()
                }
                Button {
                    label: editor.confirming ? "Allow and apply" : "Apply"
                    solid: true
                    enabled: !editor.trial && !!code.text.trim()
                    onClicked: editor.apply()
                }
            }
        }
    }
    Loader {
        active: !!editor.trial && editor.access >= 0
        visible: false
        width: 220
        height: Studio.onDesk ? 100 : Style.buttonHeight
        sourceComponent: LiveWidget {
            owner: editor
            testing: true
            desktop: Studio.onDesk
            vertical: !desktop && ["left", "right"].includes(Studio.panel?.edge)
            onReadyChanged: if (ready) Qt.callLater(editor.result, "")
            onErrorChanged: if (error) Qt.callLater(editor.result, error)
        }
    }
}
