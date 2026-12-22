// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

import QtQuick
import Quickshell
import Quickshell.Io
import Tunix.System

ShellRoot {
    id: test
    readonly property bool receiving: Quickshell.env("QS_TEST_CLIENT") === "reader"
    readonly property string message: "Tunix · selected λ 你好"
    readonly property bool isolated: !Desktop.panel && !Desktop.count && !Desktop.monitors.length
                                    && !Desktop.action("terminal") && !Desktop.activate("unknown")
    property bool transferred: false

    FloatingWindow {
        visible: true
        title: test.receiving ? "Tunix · clipboard" : "Tunix · public client"
        implicitWidth: 400
        implicitHeight: 200
        color: "#bb8721"
        Item {
            anchors.fill: parent
            focus: true
            onActiveFocusChanged: {
                if (activeFocus && !test.receiving && !reader.running)
                    console.log("QS clipboard ready");
            }
            Keys.onPressed: event => {
                if (!test.receiving && event.key === Qt.Key_A && !reader.running) {
                    Quickshell.clipboardText = test.message;
                    reader.running = true;
                    event.accepted = true;
                }
            }
            Timer {
                interval: 50
                running: test.receiving && parent.activeFocus
                repeat: true
                onTriggered: {
                    if (test.isolated && Quickshell.clipboardText === test.message) {
                        console.log("QS clipboard received");
                        Qt.quit();
                    }
                }
            }
        }
    }

    // Wait for the public peer to read the selection before moving the
    // source to another workspace. Its arrival must not give it panel rights.
    Process {
        id: reader
        command: ["/usr/libexec/tunix/qs-probe", "reader"]
        stdout: SplitParser {
            onRead: data => {
                if (data.includes("QS clipboard received")) test.transferred = true;
            }
        }
        onExited: (code, status) => {
            if (!code && !status && test.transferred && test.isolated) {
                console.log("QS public client isolated");
                closeAfterMove.start();
            }
        }
    }
    Timer {
        id: closeAfterMove
        interval: 1000
        onTriggered: Qt.quit()
    }
    Timer { interval: 8000; running: true; onTriggered: Qt.quit() }
}
