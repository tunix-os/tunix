// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

import QtQuick
import Quickshell
import Quickshell.Wayland
import Tunix.System

// One overlay follows the monitor selected by tvvt-wc. Merely showing
// this component cannot acquire the seat or create an activation serial.
PanelWindow {
    id: popup
    required property var outputs
    property double ticket: 0
    property double layer: 0
    property var hostScreen: null
    readonly property bool presenting: ticket !== 0
    onOutputsChanged: {
        if (hostScreen && !outputs.includes(hostScreen)) {
            visible = false;
            hostScreen = null;
        }
    }
    property string confirmation: ""
    property string problem: ""
    property int deferred: 0
    property int step: 0
    readonly property int gutter: 12
    readonly property int rounding: Style.compact ? 11 : Style.light ? 22 : 16
    readonly property int itemHeight: (Style.compact ? 54 : 60) + Style.growth * 3
    readonly property bool small: width < 530
    property int visibleRows: 4
    readonly property bool shortView: displayHeight < 400
    readonly property int maxRows: 7
    readonly property int chrome: shortView ? 126 : 180
    readonly property bool confirming: confirmation !== ""
    readonly property var tasks: presenting ? ToplevelManager.toplevels.values : []
    readonly property var chosen: list.currentItem
    readonly property int displayHeight: screen?.height ?? 0

    visible: false
    color: "transparent"
    implicitWidth: Math.max(1, Math.min(728, (screen?.width ?? 0) - 24))
    // Configure the layer once per opening. Changing the Wayland size on
    // every prefix forces a new configure and can reallocate EGL buffers.
    // The painted card and its hit region still shrink on short queries.
    implicitHeight: Math.max(1, Math.min(chrome + maxRows * itemHeight, displayHeight - 32))
    readonly property int cardHeight: Math.min(height, chrome + visibleRows * itemHeight)
    mask: Region { item: card }
    anchors.top: true
    margins.top: Math.floor(Math.max(0, displayHeight - chrome - maxRows * itemHeight) * 0.34)
    exclusionMode: ExclusionMode.Ignore
    WlrLayershell.layer: WlrLayer.Overlay
    WlrLayershell.namespace: "tvvt-launcher-" + layer
    WlrLayershell.keyboardFocus: WlrKeyboardFocus.OnDemand

    Component.onCompleted: Desktop.offerLauncher(true)
    Component.onDestruction: Desktop.offerLauncher(false)

    function updateTargets() {
        if (presenting && screen)
            search.setTargets(tasks, Desktop.workspaceTargets(screen.name));
    }
    onTasksChanged: updateTargets()

    function start(serial, name) {
        const output = outputs.find(o => o.name === name);
        if (!output) {
            Desktop.finishLauncher(serial, false);
            return;
        }
        // Keep at most one swapchain. A monitor change or lost Qt
        // window gets a new layer bound to the current serial.
        ticket = serial;
        step = deferred = 0;
        confirmation = problem = "";
        input.clear();
        if (!visible || hostScreen !== output ||
            !Desktop.resumeLauncher(ticket, layer, card.Window.window)) {
            visible = false;
            hostScreen = screen = output;
            layer = serial;
            visible = true;
        }
        updateTargets();
        search.begin(serial);
        input.forceActiveFocus();
    }

    function closePopup() { Desktop.finishLauncher(ticket, false); }
    function finish(serial, accepted) {
        if (serial !== ticket) return;
        ticket = 0;
        deferred = 0;
        search.end(accepted);
        input.clear();
    }

    function move(delta) {
        if (confirming) return;
        if (search.busy) {
            step += delta;
            return;
        }
        if (!list.count) return;
        list.currentIndex = ((list.currentIndex + delta) % list.count + list.count) % list.count;
        list.positionViewAtIndex(list.currentIndex, ListView.Contain);
    }
    function run(alternate, approve = false) {
        if (search.busy) {
            if (!confirming) deferred = alternate ? 2 : 1;
            return;
        }
        if (!confirming || approve)
            search.choose(list.currentIndex, alternate, approve);
    }
    function key(event) {
        const ctrl = !!(event.modifiers & Qt.ControlModifier);
        const shift = !!(event.modifiers & Qt.ShiftModifier);
        const k = event.key;
        event.accepted = true;
        if (k === Qt.Key_Escape) {
            if (confirming) confirmation = "";
            else closePopup();
        } else if (k === Qt.Key_Return || k === Qt.Key_Enter) {
            if (!event.isAutoRepeat) run(shift, confirming && ctrl);
        } else if (confirming) {
            return;
        } else if (k === Qt.Key_Down || (ctrl && k === Qt.Key_N)) move(1);
        else if (k === Qt.Key_Up) move(-1);
        else if (ctrl && k === Qt.Key_C && !input.selectedText &&
                 chosen?.provider === "Calculator") run(false);
        else if (k === Qt.Key_PageDown || k === Qt.Key_PageUp)
            move((k === Qt.Key_PageDown ? 1 : -1) * Math.max(1, Math.floor(list.height / itemHeight)));
        else if (k === Qt.Key_Backtab) move(-1);
        else if (k === Qt.Key_Tab) {
            const path = search.completion(list.currentIndex);
            if (path && path !== input.text) {
                input.text = path;
                input.cursorPosition = path.length;
            } else move(1);
        } else if (ctrl && k === Qt.Key_P) search.togglePin(list.currentIndex);
        else if (ctrl && k === Qt.Key_R) search.refresh();
        else if (ctrl && k === Qt.Key_Comma) search.configure();
        else if (ctrl && k === Qt.Key_L && !search.disabled.includes("files")) {
            input.text = "~/";
            input.cursorPosition = input.length;
        } else event.accepted = false;
    }

    Connections {
        target: Desktop
        function onShowLauncher(serial, output) { popup.start(serial, output); }
        function onLauncherClosed(serial, accepted) { popup.finish(serial, accepted); }
        function onCountChanged() { popup.updateTargets(); }
        function onDataChanged() { popup.updateTargets(); }
    }

    LauncherModel {
        id: search
        accent: Style.highlight
        onReady: {
            popup.confirmation = "";
            popup.visibleRows = Math.max(1, Math.min(popup.maxRows, count));
            list.currentIndex = count ? 0 : -1;
            list.positionViewAtBeginning();
            if (popup.step) popup.move(popup.step);
            popup.step = 0;
            if (popup.deferred) {
                const alternate = popup.deferred === 2;
                popup.deferred = 0;
                popup.run(alternate);
            }
        }
        onDismiss: Desktop.finishLauncher(popup.ticket, true)
        onConfirm: title => popup.confirmation = title
        onNotice: message => {
            if (popup.presenting) popup.problem = message;
            else Style.message(message);
        }
        onActivateWindow: window => { if (window) window.activate(); }
        onActivateWorkspace: id => {
            if (!Desktop.activate(id)) Style.message("Workspace unavailable");
        }
        onSessionAction: name => Style.action(name)
    }

    // A shadow with no blur pass. Keep the input area close to the card.
    Repeater {
        model: 3
        Rectangle {
            required property int index
            visible: popup.presenting
            x: 2 + 3 * index
            y: x + 4
            width: popup.width - x * 2
            height: popup.cardHeight - x * 2 - 4
            radius: popup.rounding + 8 - 3 * index
            color: Style.alpha("black", 0.06 + index * 0.036)
        }
    }

    Rectangle {
        id: card
        visible: popup.presenting
        height: Math.max(1, popup.cardHeight - 2 * popup.gutter)
        anchors { left: parent.left; right: parent.right; top: parent.top }
        anchors.margins: popup.gutter
        color: Style.canvas
        border.color: Qt.tint(Style.line, Style.alpha(Style.accent, 0.32))
        radius: popup.rounding

        Rectangle {
            id: field
            x: 12
            y: 12
            width: parent.width - 24
            height: popup.shortView ? 42 : 56
            radius: Math.max(6, popup.rounding - 5)
            color: Style.raised
            border.color: Style.alpha(Style.accent, 0.7)

            Icon {
                name: "search"
                ink: Style.highlight
                size: 22
                x: 15
                anchors.verticalCenter: parent.verticalCenter
            }
            Label {
                anchors.fill: input
                text: popup.small ? "Search…" : "Search apps, windows and files"
                color: Style.muted
                font.family: Style.launcherFamily
                font.pixelSize: Style.pixels + 4
                visible: !input.length && !input.preeditText.length
            }
            TextInput {
                id: input
                anchors { left: parent.left; right: settings.visible ? settings.left : cancel.left; verticalCenter: parent.verticalCenter }
                anchors.leftMargin: 52
                anchors.rightMargin: 10
                clip: true
                color: Style.ink
                font.family: Style.launcherFamily
                font.pixelSize: Style.pixels + 6
                selectedTextColor: Style.contrast
                selectionColor: Style.accent
                selectByMouse: true
                focus: true
                readOnly: popup.confirming
                Keys.priority: Keys.BeforeItem
                Keys.onPressed: event => popup.key(event)
                onTextChanged: {
                    popup.deferred = popup.step = 0;
                    popup.problem = "";
                    if (popup.presenting) search.filter(text);
                }
                Accessible.name: "Search"
            }
            Button {
                id: settings
                visible: !search.disabled.includes("settings")
                anchors { right: cancel.left; rightMargin: 4; verticalCenter: parent.verticalCenter }
                subtle: true
                icon: "sliders"
                description: "Launcher settings (Ctrl+,)"
                ink: hovered ? Style.highlight : Style.muted
                onClicked: search.configure()
            }
            Button {
                id: cancel
                anchors { right: parent.right; rightMargin: 10; verticalCenter: parent.verticalCenter }
                subtle: true
                ink: Style.muted
                label: "Esc"
                description: "Close launcher"
                onClicked: popup.closePopup()
            }
        }

        Row {
            id: modes
            visible: !popup.shortView
            anchors { right: field.right; top: field.bottom; topMargin: 6 }
            spacing: 4
            Repeater {
                model: [
                    { prefix: "@", label: "Windows", id: "windows" },
                    { prefix: ">", label: "Run", id: "commands" },
                    { prefix: "=", label: "Calculate", id: "calculator" },
                    { prefix: "~/", label: "Files", id: "files" }
                ]
                delegate: Button {
                    required property var modelData
                    readonly property string prefix: modelData.prefix
                    visible: !popup.small && !search.disabled.includes(modelData.id)
                    height: 24
                    label: prefix + "  " + modelData.label
                    active: input.text.startsWith(prefix)
                    ink: active ? Style.highlight : Style.muted
                    subtle: true
                    onClicked: {
                        input.text = prefix;
                        input.cursorPosition = prefix.length;
                        input.forceActiveFocus();
                    }
                }
            }
        }
        Label {
            anchors { left: field.left; leftMargin: 6; verticalCenter: modes.verticalCenter }
            visible: !popup.shortView
            text: search.busy ? "SEARCHING" :
                  !input.length && !search.disabled.includes("applications") ? "APPLICATIONS" :
                  search.count + (search.count === 1 ? " RESULT" : " RESULTS")
            color: Style.muted
            font.pixelSize: 11
            font.letterSpacing: 1
            font.weight: Font.DemiBold
        }

        ListView {
            id: list
            anchors { left: field.left; right: field.right; top: field.bottom; bottom: divider.top }
            anchors.topMargin: popup.shortView ? 6 : 36
            anchors.bottomMargin: 6
            clip: true
            model: search
            currentIndex: 0
            keyNavigationEnabled: false
            highlightMoveDuration: 0
            highlightResizeDuration: 0
            boundsBehavior: Flickable.StopAtBounds
            reuseItems: true
            delegate: LauncherRow {
                width: ListView.view.width
                height: popup.itemHeight
                current: ListView.isCurrentItem
                enabled: !search.busy && !popup.confirming
                onPick: alternate => {
                    list.currentIndex = index;
                    popup.run(alternate);
                }
                onPoint: list.currentIndex = index
                onPin: search.togglePin(index)
            }
            Rectangle {
                visible: list.contentHeight > list.height && list.count > 0
                x: parent.width - 3
                y: list.visibleArea.yPosition * list.height
                height: list.visibleArea.heightRatio * list.height
                width: 3
                radius: 1
                color: Style.alpha(Style.highlight, 0.55)
            }
        }
        Label {
            anchors.fill: list
            visible: !search.count
            horizontalAlignment: Text.AlignHCenter
            text: search.message
            color: Style.muted
            font.pixelSize: 15
        }
        Rectangle {
            id: divider
            x: 1
            width: parent.width - 2
            y: parent.height - (popup.shortView ? 36 : 46)
            height: 1
            color: Style.line
        }
        Row {
            visible: !popup.problem && list.count > 0
            anchors { left: field.left; right: field.right; top: divider.bottom; bottom: parent.bottom }
            topPadding: popup.shortView ? 4 : 9
            spacing: 6
            Button {
                height: 26
                label: "Enter   " + (popup.chosen?.provider === "Calculator" ? "Copy" :
                                      popup.chosen?.provider === "Command" ? "Run" :
                                      popup.chosen?.provider === "Window" ? "Focus" :
                                      popup.chosen?.provider === "Workspace" ? "Switch" :
                                      popup.chosen?.provider === "Session" ? "Select" : "Open")
                active: true
                onClicked: popup.run(false)
            }
            Button {
                height: 26
                visible: !!popup.chosen?.secondary
                label: "Shift+Enter   " + (popup.chosen?.secondary ?? "")
                subtle: true
                onClicked: popup.run(true)
            }
            Button {
                height: 26
                visible: !popup.small && !!popup.chosen?.pinnable
                label: "Ctrl+P   " + (popup.chosen?.pinned ? "Unpin" : "Pin")
                subtle: true
                onClicked: search.togglePin(list.currentIndex)
            }
        }
        Label {
            anchors { left: field.left; right: field.right; top: divider.bottom; bottom: parent.bottom }
            text: popup.problem
            color: Style.alert
            visible: !!text
        }

        Rectangle {
            visible: popup.confirming
            anchors { fill: parent; margins: 1 }
            radius: popup.rounding
            color: Style.canvas
            MouseArea { anchors.fill: parent }
            Column {
                anchors.centerIn: parent
                spacing: 16
                Label {
                    text: popup.confirmation + "?"
                    font.pixelSize: 22
                    anchors.horizontalCenter: parent.horizontalCenter
                }
                Label {
                    text: "Unsaved work may be lost."
                    color: Style.muted
                    anchors.horizontalCenter: parent.horizontalCenter
                }
                Row {
                    spacing: 12
                    anchors.horizontalCenter: parent.horizontalCenter
                    Button { label: "Esc   Cancel"; onClicked: popup.confirmation = "" }
                    Button { label: "Ctrl+Enter   Confirm"; solid: true; onClicked: popup.run(false, true) }
                }
            }
        }
    }
}
