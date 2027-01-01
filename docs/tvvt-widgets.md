# Layout files and custom widgets {#tvvt_widgets}

Use the [live editor](tvvt-shell.md#edit-the-desktop) for ordinary changes.
For hand editing, start with a copy of a preset from
`/usr/share/tvvt-shell/layouts/`. Save your own files under your account.
The compiled panel and the compositor can keep running throughout.

## Where changes go

Paths below assume the default `XDG_CONFIG_HOME` and `XDG_DATA_HOME`.

| File or directory | Role |
| --- | --- |
| `~/.config/tvvt-shell/settings.ini` | Theme, fonts and icons. A fresh login uses the theme's layout until you save a custom one. |
| `~/.config/tvvt-shell/layout.json` | Active override, watched for writes and replacement. Removing it returns to the theme layout. |
| `~/.config/tvvt-shell/layout.previous.json` | Last valid layout before an editor save. Used at startup if the active file is broken. |
| `~/.config/tvvt-shell/layouts/` | Named copies. Copy or export creates a new file. Import only changes the draft. |
| `~/.local/share/tvvt-shell/widgets/` | Account widget packages. A local package takes precedence over a system package of the same ID. |
| `/usr/share/tvvt-shell/widgets/` | Packaged widgets. The optional `tvvt-widget-examples` package supplies `storage` and `counter`. |

The editor previews changes in memory. Done saves a validated document by
atomic replacement. If the active file changes during an edit, save a copy
of the draft and cancel to pick up the external version. An invalid file
leaves the last working layout visible. Use **Layouts** to try a preset or
restore the previous save.

## Edit one widget

Press **Super+Shift+E** and right-click a widget on a panel or the desktop.
You can also select it and choose **Edit this widget…** in the inspector.

**Apply** (Ctrl+S) loads the widget on the selected output. The editor
reports syntax and initial binding errors. A successful edit becomes
part of the draft. Choose **Done** to save it or **Restore original**
to return to the installed version. Only the selected instance changes.
An instance shared across monitors uses the same saved code on each one.

| Editing | Starting source |
| --- | --- |
| Taskbar | `Tasks.qml`. Change the window filter, order, delegate or click handlers. |
| Workspaces and tray | The corresponding list and its delegates. |
| Clock and other buttons | The shared `ActionWidget.qml` source. Edits are local to this button, even when another button uses the same source. |
| Desktop card | The card's reading. The surrounding heading, footer and pass-through input policy stay with the card. |
| QML package | Its `main.qml` or your saved copy. Relative imports resolve against the package directory. |

### Execution and access

**Widget QML is shell code.** The desktop runs it directly in Quickshell
regardless of where you obtained it. A widget can use the shell's private
Wayland connection, manage windows and run programs as you. It receives
no new system privileges. Treat installing a widget, importing a layout
with code and editing a live file like editing your shell startup scripts.
Preview can run code before Done. Cancel cannot undo external actions.

The `tvvt.cell` object gives in-shell QML the live panel slot or card.
For example, a taskbar can use `tvvt.cell.panel.output` with
`ToplevelManager` from `Quickshell.Wayland`. The taskbar runs in the
same Qt Quick scene as the surrounding panel.

Use **Run separately** beside a package in the widget picker to isolate it
from the first launch. The same option in the source editor changes the
execution mode for one instance. For a fresh built-in, this offers a simple
face template. A separate process cannot use `tvvt.cell`, shell actions
or the private Wayland connection. Panel controls keep their original
actions behind a separate face. The editor asks before increasing an
existing separate widget's access or moving it into the shell.

| Layout setting | Execution |
| --- | --- |
| No `settings.access` | In Quickshell, including for local packages. |
| `0` | Separate helper. It can read accessible files, load code, replace its image under the same restrictions and receive descriptors. |
| `1`, `2`, `3` | Also allow network and DNS, file changes, or both, respectively. |
| `4` | Separate helper with ordinary application permissions, including starting programs. |

`settings.qml` stores the local source. Separately rendered code runs
during validation and again in the live helper. No validation can predict
later events or timers. If an edit breaks startup, a supervised recovery
launch skips custom widgets. You can move the layout aside from a VT.

## Layout version 1

This example places a short floating panel at the bottom of every screen
and a memory card on the desktop. A layout can have no panels at all.

```json
{
  "version": 1,
  "panels": [{
    "id": "dock", "output": "all", "edge": "bottom",
    "height": 42, "length": 75, "floating": true, "visibility": "dodge",
    "zones": {
      "start": [{"id": "apps", "type": "launcher"}],
      "center": [{"id": "running", "type": "tasks"}],
      "end": [{"id": "utc", "type": "clock", "settings": {"offset": 0}},
              {"id": "menu", "type": "session"}]
    }
  }],
  "desktop": [{
    "id": "ram", "type": "memory", "x": 0.85, "y": 0.12,
    "width": 230, "height": 120
  }],
  "snap": true
}
```

Use distinct IDs throughout one document, including when repeating the
same widget type. IDs accept letters, digits, dots, underscores and hyphens.
Output names come from `tvvt-shell --status`. The shell keeps absent displays
in the document and represents missing widget packages with a placeholder.

| Object | Fields |
| --- | --- |
| Panel or card | `output` is a display name or `all` (default). `except` lists excluded names. Customizing one display makes an independent copy with fresh IDs. |
| Panel geometry | `edge` is `top`, `bottom`, `left` or `right`. `height` sets thickness on either axis. `length` is 1–100 percent. `align` is `start`, `center` or `end`. Sizes and margins use logical pixels. |
| Panel presentation | `visibility` is `always` (reserve), `overlay`, `auto` or `dodge`. Set `floating`, `margin`, `gap`, `radius`, `color`, `border` and `opacity` (0–1). Colors are `#RRGGBB`. |
| Panel contents | `zones` has ordered lists named `start`, `center` and `end`. Omitted lists are empty. Stretchable widgets share spare room. An overfull panel scrolls. |
| Desktop card | `x` and `y` run from 0 to 1 over the space left after subtracting the card's `width` and `height`. This keeps a far-edge card on screen after a resize. |
| Desktop background | Optional top-level `wallpaper` object with `color`, absolute local image `path` and `fit` set to `fill`, `fit` or `stretch`. `snap` controls the editor's desktop grid. |

### Widget choices

| Type | Per-instance `settings` |
| --- | --- |
| `clock` | `showDate`, `showSeconds`, Qt date/time `format`, and optional fixed `offset` in minutes east of UTC. Omit the offset for the system zone. |
| `cpu`, `memory`, `disk`, `network`, `note` | These and the clock can be desktop cards. Use `graph` for a usage meter and `text` for a note. |
| `launcher`, `overview`, `workspaces`, `tasks`, `terminal`, `files` | Task and workspace models follow the local display. `iconsOnly` hides task titles. |
| `tray`, `notifications`, `volume`, `media`, `lock`, `session` | Audio, player, notification and tray controls can appear as their providers become available. `value` shows the volume or network label. |
| `spacer`, `separator` | Use `size` for fixed spacing or `stretch` to share spare space. |

Common panel options include `size`, `stretch` and `minWidth` (minimum length
along the panel). Text and icon controls also support `label`, `color`,
`showIcon` or `iconsOnly` where applicable. The microphone revocation control
remains independent of all layouts.

## Add a widget

Make a directory named after the widget ID under either widget directory.
Put a `widget.json` in it. Search for its name in the editor or reference
`ext.` followed by the ID in the layout's `type` field.

### Data-only reading

For a root filesystem readout, create `storage/widget.json` with this content.

```json
{"api":1,"id":"storage","name":"Free disk space","kind":"value",
 "icon":"disk","metric":"disk","prefix":"Root   "}
```

Choose a `metric` of `clock`, `cpu`, `memory`, `disk`, `network` or `note`.
Optional `prefix` and `suffix` are literal text. Readings share the shell's
clock and telemetry sampler. No command or script runs for these widgets.

### Live QML

For a small interactive widget, put these two files in a directory named
`counter`. In the editor, add **Click counter** to a panel. Save a change to the rectangle color to see
the widget reload independently.

**widget.json**

```json
{"api":1,"id":"counter","name":"Click counter","kind":"qml","width":130}
```

**main.qml**

```qml
import QtQuick

Rectangle {
    id: counter
    property int clicks: 0
    color: tvvt.accent
    radius: 6
    Text {
        anchors.centerIn: parent
        text: String(counter.clicks)
        color: tvvt.contrast
        font.family: tvvt.family
        font.pixelSize: tvvt.pixels
    }
    MouseArea {
        anchors.fill: parent
        onClicked: counter.clicks++
    }
}
```

| Contract | Behavior |
| --- | --- |
| Root | A Qt Quick `Item` or subclass. The shell assigns its logical size. Panel widgets can handle clicks, drag motion and wheel input. Desktop cards pass input through. |
| `tvvt` context | `settings` for this instance, resolved `options`, booleans `desktop` and `vertical`, colors `accent`, `ink`, `muted`, `canvas`, `raised`, `contrast`, and font `family` and `pixels`. |
| Reload | Saving QML or JavaScript in the package directory reloads the entry point. Qt can cache imported modules until restart. A syntax error keeps the running instance. Successful reload resets transient QML state. |
| Rendering | Direct scene rendering by default. Each separate widget uses a `tvvt-widget-host` and a shared software buffer with one frame in flight. |

### Widget-specific controls

A QML manifest can include an `options` array. The editor builds controls from
these declarations. The widget reads effective values such as
`tvvt.options.step`. The following entry makes an **Increment** slider.

```json
{"key":"step", "label":"Increment", "type":"integer", "min":1, "max":10, "default":1}
```

Each option needs a unique `key` starting with a letter, a `label`, a `type`
and a valid `default`. Use `toggle` for a boolean, `text` for a string,
`integer` for an inclusive `min` to `max` range, or `choice` with a `choices`
list of strings. The example package uses all four. The layout keeps explicit
values under `settings.custom`. Missing or incompatible values take the
current default. Unknown keys survive a round trip.
