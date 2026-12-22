// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

import QtQuick
import Quickshell
import Quickshell.Io
import Quickshell.Wayland
import Tunix.System

ShellRoot {
    id: test
    property bool seenTask: false
    property bool childIsolated: false
    property bool childExited: false
    property bool ipcReply: false
    property bool ipcDone: false
    property bool control: false
    property bool lostSelection: false
    property string trailing: ""
    property string previous: ""
    property int phase: 0

    Component.onCompleted: Telemetry.refresh()

    // An observer reading the model inside a focus notification must see
    // the updated selection even if both the old and new rows changed.
    OutputWorkspaces {
        id: localSpaces
        sourceModel: Desktop
        outputName: Desktop.monitors.length ? Desktop.monitors[0].name : ""
        onDataChanged: {
            if (test.phase >= 2 && test.phase <= 3 && selection < 0)
                test.lostSelection = true;
        }
    }

    IpcHandler {
        target: "probe"
        function ping(): string { return "qs-probe-response"; }
    }

    Process {
        id: ipc
        command: ["/usr/bin/quickshell", "ipc", "-p", "/usr/share/tunix/qs-probe/panel.qml",
                  "call", "probe", "ping"]
        stdout: SplitParser {
            onRead: data => {
                console.log("IPC:", data);
                if (data.includes("qs-probe-response")) test.ipcReply = true;
            }
        }
        onExited: (code, status) => test.ipcDone = !code && !status
    }

    Process {
        id: app
        command: ["/usr/libexec/tunix/qs-probe", "client"]
        stdout: SplitParser {
            onRead: data => {
                if (data.includes("QS clipboard ready")) console.log("QS clipboard ready");
                if (data.includes("QS public client isolated")) test.childIsolated = true;
            }
        }
        onExited: (code, status) => test.childExited = !code && !status
    }

    Connections {
        target: Desktop
        function onActionFinished(name, error) {
            if (name === "reload" && !error) test.control = true;
        }
    }

    PanelWindow {
        id: bar
        anchors { left: true; right: true; top: true }
        implicitHeight: 36
        color: "#1b2534"
        Row {
            anchors.centerIn: parent
            spacing: 12
            Repeater {
                id: workspaces
                model: Desktop
                Text {
                    required property string workspaceId
                    required property string workspaceName
                    required property var outputNames
                    required property bool selected
                    required property bool canActivate
                    text: workspaceName
                    color: selected ? Desktop.accent : "white"
                }
            }
            Repeater {
                id: tasks
                model: ToplevelManager.toplevels
                Text {
                    id: task
                    required property var modelData
                    text: modelData.title
                    color: "white"
                    onTextChanged: if (task.text === "Tunix · public client") test.seenTask = true
                }
            }
        }
    }

    // Exercise both directions of the actual Wayland model. The extra
    // workspace survives while active. Switch away after the app closes to
    // retire the vacated object and exercise renumbering and stale handles.
    Timer {
        interval: 40
        running: true
        repeat: true
        onTriggered: {
            if (!Desktop.panel || !Desktop.monitors.length || !bar.visible) return;
            const first = workspaces.itemAt(0);
            if (!first || !first.outputNames.includes(Desktop.monitors[0].name)) return;
            if (test.phase === 0) {
                test.previous = first.workspaceId;
                app.running = true;
                ipc.running = true;
                Desktop.action("reload");
                test.phase++;
            } else if (test.phase === 1 && test.seenTask && test.childIsolated) {
                console.log("QS UTF-8 clipboard transfer passed");
                const next = workspaces.itemAt(1);
                if (next && next.canActivate && Desktop.activate(next.workspaceId)) {
                    test.trailing = next.workspaceId;
                    test.phase++;
                }
            } else if (test.phase === 2 && !first.selected && localSpaces.selection === 1) {
                if (Desktop.activate(test.previous)) test.phase++;
            } else if (test.phase === 3 && first.selected && test.childExited && !tasks.count) {
                if (Desktop.activate(test.trailing)) test.phase++;
            } else if (test.phase === 4 && first.selected && first.workspaceId === test.trailing
                       && first.workspaceName === "1" && !Desktop.activate(test.previous)
                       && test.childIsolated && test.ipcReply && test.ipcDone && test.control
                       && !test.lostSelection && localSpaces.selection === 0
                       && !tasks.count && Desktop.count === 1 && Telemetry.cpuCount > 0
                       && Telemetry.cpuPercent >= 0 && Telemetry.cpuPercent <= 100
                       && Telemetry.availableBytes > 0 && Telemetry.availableBytes <= Telemetry.memoryBytes
                       && Telemetry.rootAvailableBytes > 0 && Telemetry.rootAvailableBytes < Telemetry.rootBytes
                       && !Telemetry.networkError && Telemetry.interfaces.some(
                           link => link.loopback && link.ipv4.includes("127.0.0.1") && link.ipv6.includes("::1"))) {
                stop();
                console.log("QS shell checks passed");
                Desktop.action("logout");
            }
        }
    }
    Timer {
        interval: 10000
        running: true
        onTriggered: {
            console.error("Probe deadline", test.phase, test.childExited, test.childIsolated,
                          test.ipcDone, test.ipcReply, test.control, Desktop.count, tasks.count,
                          Telemetry.cpuCount, Telemetry.cpuPercent, Telemetry.networkError);
            Desktop.action("logout");
        }
    }
}
