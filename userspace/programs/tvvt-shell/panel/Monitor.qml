// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

import QtQuick
import Tunix.System

Column {
    id: monitor
    spacing: 10
    TaskMonitor { id: tasks }
    Meter {
        width: parent.width
        symbol: "cpu"
        label: "CPU"
        fraction: Telemetry.cpuPercent / 100
        reading: Telemetry.cpuPercent < 0 ? "Sampling" :
                 Telemetry.cpuCount + " threads   " + Telemetry.cpuPercent + "%"
    }
    Meter {
        width: parent.width
        symbol: "memory"
        label: "Memory"
        fraction: Telemetry.memoryBytes ? 1 - Telemetry.availableBytes / Telemetry.memoryBytes : 0
        reading: Telemetry.memoryBytes ?
                 Style.bytes(Telemetry.availableBytes) + " available / " +
                 Style.bytes(Telemetry.memoryBytes) : "Unavailable"
    }
    Meter {
        width: parent.width
        symbol: "disk"
        label: "Root"
        fraction: Telemetry.rootBytes ? 1 - Telemetry.rootAvailableBytes / Telemetry.rootBytes : 0
        reading: Telemetry.rootBytes ?
                 Style.bytes(Telemetry.rootAvailableBytes) + " free / " +
                 Style.bytes(Telemetry.rootBytes) : "Unavailable"
    }

    Rectangle { width: parent.width; height: 1; color: Style.line }
    component TaskRow: Row {
        property string processName
        property string cpu
        property string memory
        property color ink: Style.ink
        width: monitor.width
        Label { width: parent.width * 0.54; text: parent.processName; color: parent.ink }
        Label { width: parent.width * 0.20; text: parent.cpu; color: parent.ink; horizontalAlignment: Text.AlignRight }
        Label { width: parent.width * 0.26; text: parent.memory; color: parent.ink; horizontalAlignment: Text.AlignRight }
    }
    TaskRow { processName: "Top tasks"; cpu: "CPU"; memory: "RSS"; ink: Style.highlight }
    Repeater {
        model: tasks.rows
        TaskRow {
            required property var modelData
            processName: modelData.name + "  ·  " + modelData.pid
            cpu: modelData.cpu < 0 ? "–" : modelData.cpu.toFixed(1) + "%"
            memory: modelData.rss < 0 ? "–" : Style.bytes(modelData.rss)
        }
    }
    Label {
        width: parent.width
        color: Style.muted
        font.pixelSize: 11
        text: tasks.failed ? "Process statistics unavailable" : "100% CPU = one logical processor"
    }
}
