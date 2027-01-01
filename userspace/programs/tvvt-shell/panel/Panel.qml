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
    readonly property var hosts: layers.instances
    Session { id: bus }
    Launcher { outputs: root.outputs }
    Variants {
        id: layers
        model: root.outputs
        delegate: ScreenHost { services: bus }
    }

    // Depend on live delegates. An unplugged output, a concealed bar or a
    // width-hidden widget must not keep sampling the machine in the background.
    readonly property int detail: hosts.some(h => h.bars.some(b => b.policy === "dodge"))
        ? 2 : LayoutStore.editing ? 1 : 0
    readonly property int demand: {
        let flags = 0;
        for (const host of hosts) {
            for (const spec of host.cards) flags |= Widgets.demand(spec);
            for (const bar of host.bars) {
                if (bar.concealed) continue;
                if (bar.openPage) flags |= Widgets.minutes;
                if (bar.openPage === "monitor" || bar.openPage === "network") flags |= Widgets.sample;
                for (const cell of bar.ribbon.ordered)
                    if (cell.present) flags |= Widgets.demand(cell.spec);
            }
        }
        return flags;
    }
    readonly property bool sampling: !!(demand & Widgets.sample)
    function updateSampling() {
        if (sampling && !Telemetry.interval) Telemetry.refresh();
        Telemetry.interval = sampling ? 2000 : 0;
    }
    function updateClock() {
        Style.seconds = !!(demand & Widgets.seconds);
        Style.clock.enabled = !!(demand & (Widgets.minutes | Widgets.seconds));
    }
    onDetailChanged: Desktop.observeLayout(detail)
    onSamplingChanged: updateSampling()
    onDemandChanged: updateClock()
    Component.onCompleted: {
        Studio.shell = root;
        LayoutStore.followStyle(Style.name);
        Desktop.observeLayout(detail);
        updateSampling();
        updateClock();
        if (LayoutStore.error) Style.message(LayoutStore.error);
    }
    Connections {
        target: Style
        function onNameChanged() { LayoutStore.followStyle(Style.name); }
    }
    Connections {
        target: LayoutStore
        function onStateChanged() {
            if (!LayoutStore.editing && LayoutStore.error) Style.message(LayoutStore.error);
        }
    }

    onOutputsChanged: {
        if (LayoutStore.editing) {
            Studio.drag = null; // discard old coordinates and pointer grabs
            if (!outputs.some(s => s.name === Studio.output)) Studio.cancel();
        }
    }
    Connections {
        target: Desktop
        function onEditLayout(name) { Studio.toggle(name); }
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
        function edit(): string {
            if (!root.outputs.length) return "No active output";
            if (!LayoutStore.editing) Studio.open(root.outputs[0].name);
            return "Editing";
        }
        function status(): string {
            const renderers = {};
            const panels = [];
            for (const host of layers.instances) {
                for (const bar of host.bars) {
                    renderers[host.name] = bar.backend;
                    panels.push({output:host.name, id:bar.modelData, edge:bar.edge, width:bar.width,
                                 height:bar.height, hidden:bar.concealed, widgets:bar.ribbon.ordered.length});
                }
            }
            return JSON.stringify({ style: Style.name, outputs: root.outputs.map(s => s.name),
                                    panels, editing: LayoutStore.editing, dirty: LayoutStore.dirty,
                                    clock: Desktop.clockText().time, font: Style.family, fontPixels: Style.pixels,
                                    renderers: renderers, workspaces: Desktop.count, panel: Desktop.panel,
                                    notifications: bus.notifications.length, tray: bus.tray.length,
                                    players: bus.players.length });
        }
    }
}
