// SPDX-License-Identifier: GPL-2.0-or-later
pragma Singleton
import QtCore
import QtQuick
import Quickshell
import Tunix.System

QtObject {
    id: style

    // These are presentation choices only. The compositor and login worker
    // continue to own all seat, credential and sharing decisions.
    readonly property var names: ["orbit", "bloom", "vector"]
    readonly property Settings preferences: Settings {
        location: StandardPaths.writableLocation(StandardPaths.GenericConfigLocation)
                  + "/tvvt-shell/settings.ini"
    }
    property string layout: preferences.value("layout", "vector")
    readonly property string name: names.includes(layout) ? layout : "vector"
    readonly property bool light: name === "bloom"
    readonly property bool compact: name === "vector"
    readonly property bool bottom: light
    readonly property int height: compact ? 30 : light ? 46 : 40
    readonly property int buttonHeight: compact ? 24 : light ? 34 : 28
    readonly property int radius: compact ? 3 : light ? 18 : 9
    readonly property int padding: compact ? 6 : 10
    readonly property int gap: compact ? 3 : 6
    readonly property string family: compact ? "Fira Code" : "Inter Variable"
    readonly property var colors: Desktop.themeColors(name)
    readonly property color canvas: colors.canvas
    readonly property color raised: colors.raised
    readonly property color muted: colors.muted
    readonly property color ink: colors.ink
    readonly property color line: colors.line
    readonly property color pressed: Qt.tint(raised, alpha(accent, 0.24))
    readonly property color hover: Qt.tint(raised, alpha(accent, 0.14))
    readonly property color accent: Desktop.accent
    readonly property color contrast: Desktop.accentInk
    // An arbitrary account accent can be pale on light backgrounds or dark
    // on dark ones. Preserve its exact value on filled buttons.
    readonly property color highlight: (light ? accent.hslLightness > 0.47 : accent.hslLightness < 0.55)
            ? Qt.tint(accent, alpha(ink, 0.56)) : accent
    readonly property color alert: colors.alert
    readonly property SystemClock clock: SystemClock { precision: SystemClock.Minutes }
    readonly property string time: Qt.formatTime(clock.date, "hh:mm")
    readonly property string day: Qt.formatDate(clock.date, "ddd, MMM d")
    readonly property var links: Telemetry.interfaces.filter(link => !link.loopback && link.up)
    readonly property var connected: links.find(link => link.ipv4.length || link.ipv6.length)

    property string notice: ""
    readonly property Timer clear: Timer {
        interval: 3600
        onTriggered: style.notice = ""
    }

    function alpha(color, amount) {
        return Qt.rgba(color.r, color.g, color.b, amount);
    }

    function choose(profile) {
        if (names.includes(profile)) {
            // Settings defers property writes, even across sync(). Set the
            // key directly before exposing the change to the UI or IPC peer.
            preferences.setValue("layout", profile);
            preferences.sync();
            layout = profile;
        }
        return name;
    }

    function message(text) {
        notice = text;
        clear.restart();
    }

    function action(verb, argument = "") {
        if (!Desktop.action(verb, argument))
            message("Panel connection unavailable");
    }

    function reload() {
        preferences.sync();
        layout = preferences.value("layout", "vector");
    }

    function bytes(value) {
        if (!value) return "0 B";
        const units = ["B", "KiB", "MiB", "GiB", "TiB", "PiB", "EiB"];
        const index = Math.min(units.length - 1, Math.max(0, Math.floor(Math.log2(value) / 10)));
        return (value / Math.pow(1024, index)).toFixed(index > 1 ? 1 : 0) + " " + units[index];
    }
}
