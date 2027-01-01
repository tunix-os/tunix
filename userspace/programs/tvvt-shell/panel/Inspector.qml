// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

import QtQuick

Loader {
    id: inspector
    sourceComponent: {
        switch (Studio.pane) {
        case "layouts": return layouts;
        case "desktop": return desktop;
        case "widget": if (Studio.widget) return widget;
        }
        return panel;
    }

    component Heading: Label {
        topPadding: 5
        width: parent.width
        color: Style.muted
        font.family: Style.launcherFamily
        font.pixelSize: Math.max(12, Style.pixels - 1)
        font.weight: Font.DemiBold
    }
    component Action: Button {
        width: parent.width
        height: Math.max(34, Style.buttonHeight)
        radius: 7
        opacity: enabled ? 1 : 0.4
    }
    component Check: Action {
        required property bool checked
        signal change(bool value)
        icon: checked ? "check" : "window"
        glyph: checked ? Style.highlight : Style.muted
        align: Qt.AlignLeft
        onClicked: change(!checked)
    }
    component Tint: Row {
        id: swatches
        required property string kind
        property string key: "color"
        property string value: ""
        spacing: 5
        width: parent.width
        Repeater {
            model: ["", "#101826", "#273043", "#e7edf6", "#36d1b3", "#74a9ff", "#c498ff", "#ff9979"]
            Rectangle {
                required property string modelData
                height: 26
                width: Math.max(14, Math.floor((swatches.width - manual.width - 40) / 8))
                radius: 6
                y: (manual.height - height) / 2
                border.color: swatches.value === modelData ? Style.highlight : Style.line
                border.width: swatches.value === modelData ? 2 : 1
                color: modelData || Style.raised
                Icon {
                    anchors.centerIn: parent
                    visible: !parent.modelData
                    name: "close"
                    ink: Style.ink
                    size: 13
                }
                MouseArea {
                    anchors.fill: parent
                    cursorShape: Qt.PointingHandCursor
                    onClicked: Studio.update(swatches.kind, swatches.key, parent.modelData || undefined)
                }
            }
        }
        EditText {
            id: manual
            width: Math.max(95, Style.pixels * 7)
            hint: "Default"
            value: swatches.value
            onEdited: text => {
                if (!text || /^#[a-f0-9]{6}$/i.test(text))
                    Studio.update(swatches.kind, swatches.key, text || undefined);
            }
        }
    }

    Component {
        id: panel
        Column {
            id: tools
            readonly property var spec: Studio.panel ?? ({})
            readonly property var edges: ["top", "bottom", "left", "right"]
            readonly property var labels: ["Top", "Bottom", "Left", "Right"]
            spacing: 9
            Heading { text: "On " + Studio.output }
            Flow {
                width: parent.width
                spacing: 6
                Repeater {
                    model: Studio.panels
                    Button {
                        required property var modelData
                        required property int index
                        active: modelData.id === tools.spec.id
                        label: (index + 1) + "   " + (modelData.edge ?? "top")
                        icon: "panel"
                        onClicked: Studio.inspect(Studio.output, modelData.id, "", "panel")
                    }
                }
            }
            Action {
                icon: "add"
                label: "Add panel"
                active: edges.visible
                onClicked: edges.visible = !edges.visible
            }
            Option {
                id: edges
                items: tools.edges
                labels: tools.labels
                visible: false
                current: ""
                onChosen: value => Studio.newPanel(value)
            }
            Column {
                width: parent.width
                spacing: 9
                visible: !!Studio.panel
                Heading { text: "Edge" }
                Option {
                    items: tools.edges
                    labels: tools.labels
                    current: tools.spec.edge ?? "top"
                    onChosen: value => Studio.update("panel", "edge", value)
                }
                Range {
                    title: "Thickness"
                    low: Style.buttonHeight - 2 * Style.growth
                    high: Math.max(120, Math.floor(Math.min(Studio.host?.modelData.width ?? 0,
                                                         Studio.host?.modelData.height ?? 0) / 4))
                    value: tools.spec.height ?? 36
                    onAdjust: (number, token) => Studio.update("panel", "height", number, token)
                }
                Range {
                    title: "Length"
                    low: 1; high: 100; suffix: "%"
                    value: tools.spec.length ?? 100
                    onAdjust: (number, token) => Studio.update("panel", "length", number, token)
                }
                Option {
                    items: ["start", "center", "end"]
                    labels: ["Start", "Center", "End"]
                    visible: (tools.spec.length ?? 100) < 100
                    current: tools.spec.align ?? "center"
                    onChosen: value => Studio.update("panel", "align", value)
                }
                Heading { text: "Visibility" }
                Option {
                    items: ["always", "overlay", "auto", "dodge"]
                    labels: ["Reserve", "Overlay", "Auto-hide", "Dodge"]
                    current: tools.spec.visibility ?? "always"
                    onChosen: value => Studio.update("panel", "visibility", value)
                }
                Label {
                    width: parent.width
                    text: ({always:"Keep windows clear of the panel.", overlay:"Show above normal windows.",
                            auto:"Reveal at the edge with the pointer.", dodge:"Hide when a window overlaps."})
                            [tools.spec.visibility ?? "always"]
                    color: Style.muted
                }
                Check {
                    label: "Floating panel"
                    checked: tools.spec.floating ?? false
                    onChange: value => Studio.update("panel", "floating", value)
                }
                Range {
                    title: "Outer margin"
                    low: 0; high: Math.max(64, Math.round((Studio.host?.modelData.height ?? 0) / 8))
                    value: tools.spec.margin ?? (tools.spec.floating ? 8 : 0)
                    onAdjust: (number, token) => Studio.update("panel", "margin", number, token)
                }
                Range {
                    title: "Widget spacing"
                    low: 0; high: 64
                    value: tools.spec.gap ?? Style.gap
                    onAdjust: (number, token) => Studio.update("panel", "gap", number, token)
                }
                Range {
                    title: "Corner radius"
                    low: 0; high: Math.round((tools.spec.height ?? 36) / 2)
                    value: tools.spec.radius ?? (tools.spec.floating ? Style.radius : 0)
                    onAdjust: (number, token) => Studio.update("panel", "radius", number, token)
                }
                Heading { text: "Background" }
                Tint { kind: "panel"; value: tools.spec.color ?? "" }
                Range {
                    title: "Opacity"
                    low: 0; high: 100; suffix: "%"
                    value: Math.round((tools.spec.opacity ?? 1) * 100)
                    onAdjust: (number, token) => Studio.update("panel", "opacity", number / 100, token)
                }
                Heading { text: "Border" }
                Tint { kind: "panel"; key: "border"; value: tools.spec.border ?? "" }
                Heading { text: "Display" }
                Option {
                    items: ["all"].concat(Studio.names)
                    labels: ["All displays"].concat(Studio.names)
                    current: tools.spec.output ?? "all"
                    onChosen: value => Studio.setOutput(value)
                }
                Action {
                    visible: (tools.spec.output ?? "all") === "all"
                    icon: "window"
                    label: "Customize only this display"
                    onClicked: Studio.copyPanel(true)
                }
                Action { icon: "copy"; label: "Duplicate here"; onClicked: Studio.copyPanel(false) }
                Action {
                    icon: "trash"
                    ink: Style.alert
                    label: "Remove panel"
                    onClicked: Studio.removePanel()
                }
            }
            Label {
                visible: !Studio.panel
                text: "No panels here. Reopen with Super+Shift+E."
                color: Style.muted
                width: parent.width
            }
        }
    }

    Component {
        id: widget
        Column {
            id: edit
            spacing: 10
            readonly property string type: Studio.widget?.type ?? ""
            readonly property var opts: Studio.widget?.settings ?? ({})
            readonly property bool clock: type === "clock"
            readonly property bool metric: ["cpu","memory","disk"].includes(type)
            readonly property bool basic: !["spacer","separator","tasks","tray","workspaces"].includes(type)
            readonly property var entry: Widgets.info(type)
            // Packages supply data, never editor components or handlers.
            // One delegate per field preserves focus while the value changes.
            readonly property var fields: entry.options ?? []
            readonly property var values: WidgetCatalog.resolve(fields, opts.custom ?? {})
            Repeater {
                model: edit.fields
                Loader {
                    id: field
                    required property var modelData
                    readonly property string key: modelData.key
                    readonly property var value: edit.values[key]
                    width: edit.width
                    sourceComponent: modelData.type === "toggle" ? toggle
                        : modelData.type === "integer" ? slider : input
                    function set(value, token = "") { Studio.update("option", key, value, token); }
                    Component {
                        id: toggle
                        Check {
                            label: field.modelData.label
                            checked: field.value
                            onChange: value => field.set(value)
                        }
                    }
                    Component {
                        id: slider
                        Range {
                            title: field.modelData.label
                            low: field.modelData.min
                            high: field.modelData.max
                            suffix: ""
                            value: field.value
                            onAdjust: (number, token) => field.set(number, token)
                        }
                    }
                    Component {
                        id: input
                        Column {
                            spacing: 5
                            Heading { text: field.modelData.label }
                            Option {
                                visible: field.modelData.type === "choice"
                                items: field.modelData.choices ?? []
                                current: field.value
                                onChosen: value => field.set(value)
                            }
                            EditText {
                                visible: field.modelData.type === "text"
                                value: field.value
                                onEdited: value => field.set(value, Studio.selected + ":" + field.key)
                            }
                        }
                    }
                }
            }
            Action {
                visible: edit.fields.length > 0
                label: "Reset widget options"
                icon: "undo"
                onClicked: Studio.update("settings", "custom", undefined)
            }
            Heading { text: "Placement" }
            Option {
                visible: !!Studio.panel && !Studio.onDesk
                items: Studio.panels.map(p => p.id)
                labels: Studio.panels.map((p, i) => (i + 1) + "   " + (p.edge ?? "top"))
                current: Studio.selection?.panel?.id ?? ""
                onChosen: value => Studio.toZone(Studio.selection.zone, value)
            }
            Option {
                items: !Studio.panel ? ["desktop"] : Widgets.info(edit.type).desktop
                    ? ["start","center","end","desktop"] : ["start","center","end"]
                labels: Studio.panel ? ["Start","Center","End","Desktop"] : ["Desktop"]
                current: Studio.selection?.zone ?? ""
                onChosen: value => Studio.toZone(value)
            }
            Flow {
                spacing: 6
                width: parent.width
                Button { label: "Earlier"; icon: "back"; onClicked: Studio.nudge(-1, false) }
                Button { label: "Later"; icon: "more"; onClicked: Studio.nudge(1, false) }
                Button { label: "Duplicate"; icon: "copy"; onClicked: Studio.add(edit.type, true) }
            }
            Action { icon: "note"; label: "Edit this widget…"; onClicked: Studio.coding = true }
            Heading { text: "Appearance" }
            Tint { kind: "settings"; value: edit.opts.color ?? "" }
            EditText {
                visible: edit.type === "note"
                hint: "Note text"
                value: edit.opts.text ?? ""
                onEdited: text => Studio.update("settings", "text", text, "text-" + Studio.selected)
            }
            EditText {
                visible: (Studio.onDesk || edit.basic) && (Studio.onDesk || !edit.clock)
                hint: "Custom label"
                value: edit.opts.label ?? ""
                onEdited: text => Studio.update("settings", "label", text, "label-" + Studio.selected)
            }
            Check {
                visible: edit.clock
                label: "Show date"
                checked: edit.opts.showDate ?? true
                onChange: value => Studio.update("settings", "showDate", value)
            }
            Check {
                visible: edit.clock
                label: "Show seconds"
                checked: edit.opts.showSeconds ?? false
                onChange: value => Studio.update("settings", "showSeconds", value)
            }
            EditText {
                visible: edit.clock
                hint: "Qt time format, e.g. HH:mm"
                value: edit.opts.format ?? ""
                onEdited: text => Studio.update("settings", "format", text, "clock-" + Studio.selected)
            }
            Check {
                visible: edit.clock
                label: "Use a fixed UTC offset"
                checked: edit.opts.offset !== undefined
                onChange: value => Studio.update("settings", "offset", value ? 0 : undefined)
            }
            Range {
                visible: edit.clock && edit.opts.offset !== undefined
                title: "UTC offset"
                low: -720; high: 840; suffix: " min"
                value: edit.opts.offset ?? 0
                onAdjust: (number, token) => Studio.update("settings", "offset", number, token)
            }
            Check {
                visible: edit.metric && Studio.onDesk
                label: "Usage meter"
                checked: edit.opts.graph ?? true
                onChange: value => Studio.update("settings", "graph", value)
            }
            Check {
                visible: !Studio.onDesk && ["network", "volume"].includes(edit.type)
                label: "Show value"
                checked: edit.opts.value ?? false
                onChange: value => Studio.update("settings", "value", value)
            }
            Check {
                visible: !Studio.onDesk && edit.entry.kind !== "qml" && (edit.basic || edit.type === "tasks")
                label: "Icons only"
                checked: edit.opts.iconsOnly ?? false
                onChange: value => Studio.update("settings", "iconsOnly", value)
            }
            Check {
                visible: !Studio.onDesk && edit.entry.kind !== "qml" && edit.basic && !edit.opts.iconsOnly
                label: "Show icon"
                checked: edit.opts.showIcon ?? !(edit.clock && Style.compact)
                onChange: value => Studio.update("settings", "showIcon", value)
            }
            Check {
                visible: !Studio.onDesk
                label: "Stretch to fill"
                checked: edit.opts.stretch ?? ["spacer","tasks"].includes(edit.type)
                onChange: value => Studio.update("settings", "stretch", value)
            }
            Range {
                visible: !Studio.onDesk
                title: "Size  ·  0 uses content"
                low: 0; high: Math.max(1, Studio.host?.modelData.width ?? 0)
                value: edit.opts.size ?? 0
                onAdjust: (number, token) => Studio.update("settings", "size", number, token)
            }
            Range {
                visible: !Studio.onDesk
                title: "Hide on panels shorter than"
                low: 0; high: Math.max(1, Studio.host?.modelData.width ?? 0)
                value: edit.opts.minWidth ?? 0
                onAdjust: (number, token) => Studio.update("settings", "minWidth", number, token)
            }
            Action { label: "Add another widget"; icon: "add"; onClicked: Studio.pane = "widgets" }
            Action {
                icon: "trash"
                ink: Style.alert
                label: "Remove widget"
                onClicked: Studio.removeWidget()
            }
        }
    }

    Component {
        id: desktop
        Column {
            spacing: 10
            Action {
                label: "Add a desktop widget"
                icon: "add"
                solid: true
                onClicked: { Studio.zone = "desktop"; Studio.pane = "widgets"; }
            }
            Check {
                label: "Snap to grid"
                checked: Studio.snapping
                onChange: value => Studio.update("desktop", "snap", value)
            }
            Heading { text: "Wallpaper" }
            Tint { kind: "wallpaper"; value: Studio.document.wallpaper?.color ?? "" }
            EditText {
                id: image
                hint: "Local image path, then Enter"
                value: Studio.document.wallpaper?.path ?? ""
                onSubmitted: text => Studio.update("wallpaper", "path", text)
            }
            Option {
                items: ["fill", "fit", "stretch"]
                labels: ["Fill", "Fit", "Stretch"]
                current: Studio.document.wallpaper?.fit ?? "fill"
                onChosen: value => Studio.update("wallpaper", "fit", value)
            }
            Label {
                text: "Wallpaper shows behind the Big Terminal. Hide the terminal in TVVT Settings to see it."
                color: Style.muted
                width: parent.width
                wrapMode: Text.Wrap
                maximumLineCount: 5
            }
            Action {
                label: "Remove wallpaper"
                visible: !!Studio.document.wallpaper
                onClicked: Studio.update("desktop", "wallpaper", undefined)
            }
        }
    }

    Component {
        id: layouts
        Column {
            spacing: 10
            Action {
                icon: "palette"
                label: LayoutStore.followsTheme ? "Following the shell theme" : "Use theme layout"
                active: LayoutStore.followsTheme
                onClicked: LayoutStore.useTheme()
            }
            Heading { text: "Fixed layouts  ·  keep the same colors" }
            Option {
                items: ["vector", "orbit", "bloom"]
                labels: ["Vector", "Orbit", "Bloom"]
                current: ""
                onChosen: value => LayoutStore.preset(value)
            }
            Action {
                label: "Restore previous save"
                icon: "undo"
                onClicked: LayoutStore.restore()
            }
            Heading { text: "Saved layouts" }
            Repeater {
                model: LayoutStore.saved
                Action {
                    required property string modelData
                    icon: "panel"
                    label: modelData
                    onClicked: LayoutStore.load(modelData)
                }
            }
            EditText {
                id: title
                property string entry
                hint: "Layout name"
                onEdited: text => entry = text
                onSubmitted: text => save.saveCopy(text)
            }
            Action {
                id: save
                icon: "copy"
                label: "Save a copy"
                function saveCopy(name) {
                    if (LayoutStore.saveAs(name)) {
                        Studio.feedback = "Saved " + name;
                        title.clear();
                    }
                }
                onClicked: save.saveCopy(title.entry)
            }
            Heading { text: "Share a layout" }
            Label {
                width: parent.width
                wrapMode: Text.Wrap
                maximumLineCount: 4
                text: "Import only trusted layouts. Preview can run QML in your desktop shell."
            }
            EditText {
                id: path
                property string entry
                hint: "File path, e.g. ~/layout.json"
                onEdited: text => entry = text
            }
            Option {
                items: ["Import", "Export"]
                current: ""
                onChosen: value => {
                    if (value === "Import") LayoutStore.importFile(path.entry);
                    else if (LayoutStore.exportFile(path.entry)) Studio.feedback = "Exported " + path.entry;
                }
            }
        }
    }
}
