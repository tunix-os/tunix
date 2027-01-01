// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

import QtQuick
import Tunix.System
import Quickshell.Services.Mpris

Button {
    id: control
    property var ownerCell: tvvt.cell
    readonly property string kind: ownerCell.kind
    readonly property var settings: ownerCell.options
    readonly property var player: kind === "media" ? ownerCell.panel.services.players[0] : null
    readonly property bool shortLabel: ownerCell.upright || (settings.iconsOnly ?? false)
    readonly property string popup: {
        switch (kind) {
        case "clock": return "calendar";
        case "memory": case "cpu": case "disk": return "monitor";
        case "network": return "network";
        case "volume": return "audio";
        case "notifications": case "session": return "session";
        default: return "";
        }
    }
    icon: {
        if (ownerCell.info.missing) return "missing";
        if (ownerCell.stackedClock) return "";
        if (!shortLabel && ((settings.showIcon === false && label) || kind === "note" ||
                (kind === "clock" && settings.showIcon !== true &&
                (Style.compact || ownerCell.panel.slim)))) return "";
        if (kind === "network" && !Style.connected) return "offline";
        if (kind === "volume" && Sound.muted) return "muted";
        if (kind === "media" && player?.isPlaying) return "pause";
        return ownerCell.info.icon;
    }
    iconSize: kind === "launcher" ? 21 : kind === "session" ? 18 : 16
    description: ownerCell.info.title + (label ? "   " + label : "")
    Label {
        anchors { fill: parent; margins: 1 }
        visible: ownerCell.stackedClock
        text: visible ? Widgets.time({offset:ownerCell.options.offset,
                format:ownerCell.options.showSeconds ? "HH\nmm\nss" : "HH\nmm"}) : ""
        color: control.ink
        fontSizeMode: Text.Fit
        minimumPixelSize: 8
        maximumLineCount: 3
        horizontalAlignment: Text.AlignHCenter
        font.weight: Font.DemiBold
    }
    label: {
        if (shortLabel) return "";
        if (ownerCell.info.missing) return ownerCell.info.title;
        if (kind === "clock") {
            const date = settings.offset === undefined ? Style.day
                : Widgets.time({offset:settings.offset, format:"ddd, MMM d"});
            return ((settings.showDate ?? ownerCell.panel.wide) ? date + "    " : "")
                + Widgets.time(settings);
        }
        if (kind === "launcher" && !ownerCell.panel.wide) return "";
        if (kind === "notifications") return ownerCell.panel.services.notifications.length.toString();
        if (kind === "volume" && settings.value) return Sound.volume + "%";
        if (kind === "network" && !settings.value) return settings.label || "";
        return settings.label || Widgets.reading(kind, settings);
    }
    buttons: kind === "launcher" ? Qt.LeftButton | Qt.RightButton : Qt.LeftButton
    active: !!popup && ownerCell.panel.openPage === popup
    solid: (kind === "launcher" && !Style.compact) || (kind === "session" && Style.light)
    subtle: !Style.light && kind !== "session" && kind !== "notifications" &&
        !(kind === "clock" && ownerCell.zone === "center")
    glyph: {
        if (settings.color) return settings.color;
        if (solid) return Style.contrast;
        if (ownerCell.info.missing) return Style.alert;
        if ((kind === "volume" && Sound.muted) || (kind === "network" && !Style.connected))
            return Style.muted;
        if (kind === "launcher" || kind === "network" || kind === "notifications"
            || kind === "clock" || popup === "monitor") return Style.highlight;
        return ink;
    }
    ink: settings.color || (solid ? Style.contrast : active ? Style.highlight : Style.ink)
    onClicked: button => {
        if (popup) ownerCell.panel.toggle(popup, this);
        else if (kind === "launcher") {
            if (button === Qt.RightButton) Style.action("terminal");
            else Style.action("launcher", ownerCell.panel.output?.name ?? "");
        } else if (kind === "media" && player?.canTogglePlaying) player.togglePlaying();
        else if (["overview","terminal","files","lock"].includes(kind)) Style.action(kind);
    }
    onWheelStep: step => { if (kind === "volume") Sound.step(-step * 5); }
}
