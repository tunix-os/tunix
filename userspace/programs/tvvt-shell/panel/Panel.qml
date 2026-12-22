// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

import QtQuick
import Quickshell
import Quickshell.Io
import Tunix.System

Scope {
    id: root

    // Qt supplies a placeholder screen when the last real output disappears.
    // A live screen and a matching named slot are both required. No identity
    // or position survives a detach merely because the list index survived.
    readonly property var outputs: Quickshell.screens.filter(screen => screen && screen.name
        && Desktop.monitors.some(m => m.name === screen.name))
    Session { id: bus }
    Launcher { outputs: root.outputs }
    Variants {
        id: layers
        model: root.outputs
        delegate: Bar { services: bus }
    }

    // One sampler and clock per engine, regardless of monitor count. Retire
    // periodic work when parked. Reconnection triggers one fresh observation.
    onOutputsChanged: {
        Telemetry.interval = outputs.length ? 2000 : 0;
        Style.clock.enabled = outputs.length > 0;
        if (outputs.length) Telemetry.refresh();
    }
    Connections {
        target: Desktop
        function onAppearanceReloaded() { Style.reload(); }
        function onMediaMessage(message) { Style.message(message); }
        function onActionFinished(name, error) {
            if (error) Style.message(name + " unavailable (" + error + ")");
        }
    }

    // Quickshell IPC is deliberately limited to cosmetic changes and liveness.
    // Never forward an IPC request to the private Wayland control channel.
    IpcHandler {
        target: "tvvt"
        function style(name: string): string { return Style.choose(name); }
        function status(): string {
            const renderers = {};
            for (const bar of layers.instances)
                if (bar.modelData) renderers[bar.modelData.name] = bar.backend;
            return JSON.stringify({ style: Style.name, outputs: root.outputs.map(s => s.name),
                                    clock: Style.time, font: Style.family, fontPixels: Style.pixels,
                                    renderers: renderers, workspaces: Desktop.count, panel: Desktop.panel,
                                    notifications: bus.notifications.length, tray: bus.tray.length,
                                    players: bus.players.length });
        }
    }
}
