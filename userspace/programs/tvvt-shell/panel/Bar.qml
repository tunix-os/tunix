// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

import QtQuick
import Quickshell
import Quickshell.Wayland
import Tunix.System

PanelWindow {
    id: bar
    required property var modelData
    required property var services
    screen: modelData
    anchors { left: true; right: true; top: !Style.bottom; bottom: Style.bottom }
    implicitHeight: Style.height
    color: Style.canvas
    WlrLayershell.namespace: "tvvt-shell"
    // Popups inherit the layer's keyboard policy. Request input only
    // while the dashboard is open so a taskbar click never steals focus.
    WlrLayershell.keyboardFocus: dashboard.active ? WlrKeyboardFocus.OnDemand
                                                : WlrKeyboardFocus.None
    readonly property bool wide: width >= 920
    readonly property bool slim: width < 580
    readonly property int inset: Style.compact ? 6 : 10
    readonly property bool centered: wide && !Style.light && !Style.compact
        && controls.x - inset >= (width + time.width) / 2
    // Read the scene graph that actually attached to this window. A request
    // for EGL is insufficient evidence after a provider or panel restart.
    readonly property string backend: {
        switch (contentItem.GraphicsInfo.api) {
        case GraphicsInfo.OpenGL: return "opengl";
        case GraphicsInfo.Software: return "software";
        default: return "unknown";
        }
    }
    onBackendChanged: {
        if (backend !== "unknown" && (Quickshell.env("TUNIX_PANEL_PROFILE") === "1"
                || Quickshell.env("TUNIX_DESKTOP_DEBUG") === "1"))
            console.log("TVVT scene graph=" + backend);
    }

    property string page: "session"
    property real origin: 0
    function toggle(kind = "session", source = null) {
        if (dashboard.active) dashboard.active = false;
        else {
            page = kind;
            origin = source ? source.mapToItem(contentItem, source.width / 2, 0).x : width;
            if (kind === "network" || kind === "monitor") Telemetry.refresh();
            dashboard.active = true;
        }
    }

    Rectangle {
        anchors { left: parent.left; right: parent.right; bottom: parent.bottom }
        visible: Style.compact
        height: 1
        color: Style.highlight
    }
    Row {
        id: left
        anchors { left: parent.left; leftMargin: bar.inset; verticalCenter: parent.verticalCenter }
        spacing: Style.gap
        Button {
            id: launcher
            icon: "mark"
            iconSize: 21
            solid: !Style.compact
            subtle: Style.compact
            glyph: Style.compact ? Style.highlight : Style.contrast
            label: Style.compact && bar.wide ? "TUNIX" : ""
            description: "Search applications, windows and files"
            buttons: Qt.LeftButton | Qt.RightButton
            onClicked: button => {
                if (button === Qt.RightButton) Style.action("terminal");
                else Style.action("launcher", bar.screen.name);
            }
        }
        Button {
            visible: !bar.slim
            icon: "grid"
            description: "Show overview"
            subtle: true
            onClicked: Style.action("overview")
        }
        Workspaces {
            output: bar.modelData?.name ?? ""
            room: Math.min(bar.width * 0.22, Math.max(0, bar.width - 220))
            visible: room >= Style.buttonHeight
        }
        Button {
            visible: Style.light && bar.wide
            icon: "terminal"
            description: "Open terminal"
            onClicked: Style.action("terminal")
        }
    }

    Tasks {
        id: tasks
        output: bar.modelData
        anchors {
            left: left.right; leftMargin: bar.inset
            right: time.visible ? time.left : controls.left
            rightMargin: bar.inset
            verticalCenter: parent.verticalCenter
        }
        visible: width >= 84 && !Style.notice && !bar.services.latest
    }

    Label {
        visible: !!Style.notice
        text: Style.notice
        color: Style.alert
        anchors { left: tasks.left; right: tasks.right; verticalCenter: parent.verticalCenter }
    }

    Button {
        visible: width > 72 && !Style.notice && !!bar.services.latest
        anchors { left: tasks.left; right: tasks.right; verticalCenter: parent.verticalCenter }
        label: bar.services.latest ? bar.services.latest.appName + "    " + bar.services.latest.summary : ""
        align: Qt.AlignLeft
        glyph: Style.highlight
        icon: "bell"
        onClicked: bar.toggle()
    }

    Button {
        id: time
        visible: bar.width >= 310
        anchors.verticalCenter: parent.verticalCenter
        x: bar.centered ? Math.round((bar.width - width) / 2) : controls.x - bar.inset - width
        label: bar.wide ? Style.day + "    " + Style.time : Style.time
        icon: bar.slim || Style.compact ? "" : "time"
        glyph: Style.highlight
        subtle: !bar.centered
        description: "Show calendar"
        active: dashboard.active && bar.page === "calendar"
        onClicked: bar.toggle("calendar", this)
    }

    Row {
        id: controls
        anchors { right: parent.right; rightMargin: bar.inset; verticalCenter: parent.verticalCenter }
        spacing: Style.gap
        Tray {
            panel: bar
            room: bar.wide ? Math.floor(bar.width * 0.1) : 0
        }
        Button {
            visible: !bar.slim && bar.services.notifications.length > 0
            icon: "bell"
            glyph: Style.highlight
            label: bar.services.notifications.length.toString()
            onClicked: bar.toggle()
        }
        Button {
            visible: bar.wide
            icon: "cpu"
            glyph: Style.highlight
            label: Telemetry.cpuPercent < 0 ? "–" : Telemetry.cpuPercent + "%"
            description: "CPU usage"
            width: 76 + 3 * Style.growth
            subtle: !Style.light
            active: dashboard.active && bar.page === "monitor"
            onClicked: bar.toggle("monitor", this)
        }
        Button {
            visible: bar.wide
            icon: "memory"
            glyph: Style.highlight
            label: Telemetry.memoryBytes ? Style.bytes(Telemetry.memoryBytes - Telemetry.availableBytes) : "–"
            description: "Memory in use"
            width: 108 + 6 * Style.growth
            subtle: !Style.light
            active: dashboard.active && bar.page === "monitor"
            onClicked: bar.toggle("monitor", this)
        }
        Button {
            visible: Sound.microphone
            icon: "microphone"
            description: "Stop microphone access for this login"
            glyph: Style.alert
            onClicked: Sound.revoke()
        }
        Button {
            visible: !bar.slim && Sound.available
            icon: Sound.muted ? "muted" : "speaker"
            description: Sound.device + "    " + Sound.volume + "%"
            glyph: Sound.muted ? Style.muted : Style.highlight
            subtle: !Style.light
            active: dashboard.active && bar.page === "audio"
            onClicked: bar.toggle("audio", this)
            onWheelStep: step => Sound.step(-step * 5)
        }
        Button {
            visible: !bar.slim
            icon: Style.connected ? "network" : "offline"
            description: "Network status"
            glyph: Style.connected ? Style.highlight : Style.muted
            subtle: !Style.light
            active: dashboard.active && bar.page === "network"
            onClicked: bar.toggle("network", this)
        }
        Button {
            visible: !bar.slim
            icon: "lock"
            description: "Lock session"
            subtle: true
            onClicked: Style.action("lock")
        }
        Button {
            icon: "sliders"
            iconSize: 18
            description: "Session controls"
            active: dashboard.active && bar.page === "session"
            solid: Style.light
            onClicked: bar.toggle()
        }
    }

    LazyLoader {
        id: dashboard
        Dashboard {
            panel: bar
            onDismiss: dashboard.active = false
        }
    }
}
