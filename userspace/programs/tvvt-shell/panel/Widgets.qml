// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

pragma Singleton
import QtQuick
import Tunix.System

// This catalog, never a URL or command from a layout, maps an ID to behavior.
// New instances carry a separate persistent id so two clocks can differ.
QtObject {
    readonly property var builtin: [
        { type: "launcher", icon: "mark", title: "App launcher" },
        { type: "overview", icon: "grid", title: "Overview" },
        { type: "workspaces", icon: "work", title: "Workspaces" },
        { type: "tasks", icon: "window", title: "Running apps" },
        { type: "clock", icon: "time", title: "Clock and calendar", desktop: true },
        { type: "tray", icon: "grid", title: "System tray" },
        { type: "notifications", icon: "bell", title: "Notifications" },
        { type: "cpu", icon: "cpu", title: "CPU usage", desktop: true },
        { type: "memory", icon: "memory", title: "Memory", desktop: true },
        { type: "disk", icon: "disk", title: "Disk usage", desktop: true },
        { type: "volume", icon: "speaker", title: "Volume" },
        { type: "network", icon: "network", title: "Network", desktop: true },
        { type: "media", icon: "play", title: "Media player" },
        { type: "terminal", icon: "terminal", title: "Terminal" },
        { type: "files", icon: "files", title: "Files" },
        { type: "lock", icon: "lock", title: "Lock" },
        { type: "session", icon: "sliders", title: "Session controls" },
        { type: "spacer", icon: "space", title: "Spacer" },
        { type: "separator", icon: "divider", title: "Divider" },
        { type: "note", icon: "note", title: "Text and notes", desktop: true }
    ]
    readonly property var catalog: builtin.concat(WidgetCatalog.entries)

    function info(type) {
        return catalog.find(entry => entry.type === type)
            ?? { type: type, title: "Missing: " + type, icon: "missing", missing: true };
    }

    function applies(spec, name) {
        return (spec.output === "all" || !spec.output || spec.output === name)
            && !(spec.except ?? []).includes(name);
    }

    function items(document, name) {
        const slots = (document.desktop ?? []).filter(w => applies(w, name));
        for (const p of document.panels) {
            if (!applies(p, name)) continue;
            for (const zone of ["start","center","end"])
                slots.push(...(p.zones[zone] ?? []));
        }
        return slots;
    }

    readonly property int sample: 1
    readonly property int minutes: 2
    readonly property int seconds: 4

    function demand(spec) {
        switch (info(spec.type).metric ?? spec.type) {
        case "cpu": case "memory": case "disk": case "network": return sample;
        case "clock": return spec.settings?.showSeconds || spec.settings?.format?.includes("s")
                                ? seconds : minutes;
        default: return 0;
        }
    }

    function time(settings) {
        if (!settings.format && !settings.showSeconds && settings.offset === undefined)
            return Style.time;
        // Use libc's current civil offset for local time, including when
        // switching zones after Qt cached the old one. Explicit offsets
        // share the same minute/second tick without a per-clock timer.
        const twelve = Style.calendar.twelve;
        const fmt = settings.format || ((twelve ? "h:mm" : "HH:mm")
                    + (settings.showSeconds ? ":ss" : "") + (twelve ? " AP" : ""));
        return Desktop.formatClock(settings.offset ?? Style.calendar.offset ?? 0, fmt, Style.clock.date);
    }

    function reading(type, settings) {
        switch (type) {
        case "clock": return time(settings);
        case "cpu": return Telemetry.cpuPercent < 0 ? "–" : Telemetry.cpuPercent + "%";
        case "memory": return Telemetry.memoryBytes
            ? Style.bytes(Telemetry.memoryBytes - Telemetry.availableBytes) : "–";
        case "disk": return Telemetry.rootBytes ? Style.bytes(Telemetry.rootAvailableBytes) + " free" : "–";
        case "network": return Style.connected ? Style.connected.name : "Offline";
        case "note": return settings.text || "Note";
        default:
            const entry = info(type);
            if (entry.kind === "value")
                return entry.prefix + reading(entry.metric, settings) + entry.suffix;
            return "";
        }
    }
}
