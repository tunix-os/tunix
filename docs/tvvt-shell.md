# Quickshell panel and layouts {#tvvt_shell}

`tvvt-shell` runs Quickshell as the default panel for the [TVVT desktop](tvvt.md).
It connects directly to `tvvt-wc`, alongside the Big Terminal and ordinary
Wayland apps. The demo opens **Vector** on each monitor with the **Night** lock screen. For the minimalist
alternative, select **Waybar** under **TVVT Settings → Appearance → Panel at login**, apply and log back in.

## Try it

| Where | Command | Effect |
| --- | --- | --- |
| Build host | `make -j32 demo` | Fresh disk with a software-rendered Quickshell desktop. Use `DEMO_PANEL=waybar` or `DEMO_PANEL=none` to override it. |
| VirGL host | `make -j32 demo QEMU_VIRGL=1` | Request the EGL desktop and Qt Quick's OpenGL scene graph. See [VirGL prerequisites](graphics-render-plan.md). |
| Logged-in physical VT | `TVVT_PANEL=waybar startwayland` | Use Waybar for this session. Append `--gpu` to request EGL. |
| Guest terminal | `tvvt-shell --select waybar` | Choose the panel for the next graphical login. Also accepts `quickshell`, `none` and `default` (clear the account preference). |
| Running session | `tvvt-shell --status` | Query the active layout, outputs, actual scene graph per panel, workspace count and panel connection. |
| Running session | `tvvt-shell --edit` | Open the live panel and widget editor. |
| Running session | `tvvt-shell --style bloom` | Switch to the light palette. With theme layout enabled, move the panel to the bottom. |

`startwayland` checks `TVVT_PANEL`, the account's `tvvt-wc/panel` under
`$XDG_CONFIG_HOME` (normally `~/.config`), then `/etc/tvvt-wc/panel`.
The files contain one name. With no preference the launcher selects
Quickshell. If the launcher or the Quickshell binary is missing, it tries
Waybar and leaves the preference intact. For an explicitly bare session use
`startwayland --desktop`. A new `make demo` recreates the disk and its account settings.

## Edit the desktop

Press **Super+Shift+E**, right-click a blank part of a panel or choose
**Edit panels and widgets** in the sliders menu or **TVVT Settings → Appearance**.
Try dragging the clock to the center and adding a second one for another time
zone. The running desktop previews the changes. Drag the inspector by its
heading to get it out of the way.

| Tool | What to try |
| --- | --- |
| Edit this widget… | Right-click a widget in edit mode to open its [QML editor](tvvt-widgets.md#edit-one-widget). Apply previews it and Done saves the layout. |
| Widgets | Search, select Start, Center, End or Desktop, then press Enter or drag the item onto a target. Select an instance to change its settings. |
| Panels | Add a panel or drag its handle to another edge or monitor. Adjust thickness, length, alignment, spacing, visibility, colors and opacity. |
| Display | The original panel is shared across displays. **Customize only this display** creates an independent copy and keeps the shared layout for other displays. |
| Desktop | Drag a card by its face, resize from the lower right and enable grid snapping. Cards pass clicks through to the Big Terminal outside edit mode. The wallpaper sits behind the terminal. |
| Layouts | Preview a preset, restore the previous save, save a named copy, or import and export [JSON layouts](tvvt-widgets.md). Copies and exports are separate from Done. |

| Shortcut in the editor | Action |
| --- | --- |
| Ctrl+F | Open the widget picker. Enter inserts the first match. |
| Tab / Shift+Tab | Select the next or previous widget. |
| Arrow keys / Delete | Move or remove the selected widget. |
| Ctrl+Z / Ctrl+Shift+Z | Undo or redo. One slider drag is one change. |
| Ctrl+S / Done | Publish the draft for this account. |
| Escape / Cancel | Leave a text field, stop a drag or cancel the draft. |

A **Reserve** panel keeps ordinary windows clear. **Overlay** stays above
them without reserving space. **Auto-hide** leaves a narrow reveal strip.
**Dodge** hides only while a window overlaps. Hover over the strip to reveal
either hidden panel. The editor shows every panel and temporarily exposes
widgets hidden by a small display or an absent device.

Locking or disconnecting the display being edited cancels the draft. If you
remove every panel, **Super+Shift+E** and `tvvt-shell --edit` still work.
A new `make demo` replaces the guest disk. Export your layout off the guest
before recreating it.

## Pick a layout

Click the sliders at the far right and open **TVVT Settings → Appearance**. Choose a shell theme
and lock screen, then press **Apply**. The shell theme selector offers
the same layouts as `tvvt-shell --style`. Preferences live in
`tvvt-shell/settings.ini` in the account's configuration directory.
Press **Escape** or click outside to close the popup and resume typing.

| Name | Edge and default height in logical pixels | Appearance |
| --- | --- | --- |
| `orbit` | Top, 40 | Dark surface, centered clock on wide screens, rounded controls. |
| `bloom` | Bottom, 46 | Pale background, pill controls and a right-aligned clock. |
| `vector` | Top, 30 | Compact Fira Code labels, square corners and a thin accent line. |

The first custom save separates layout from theme. Changing theme still
updates the palette, fonts and control styling. Select **Layouts → Use theme
layout** and **Done** to follow the theme's panel placement again.

The panel grows for UI fonts larger than 14 logical pixels.
[Font preferences](tvvt.md#fonts) use `fontFamily`, `fontPixels`,
`fixedFamily` and `fixedPixels` in the same file.
The clock follows the [system time settings](fast-clock.md#date-and-time-settings).
Run `tvvt-shell --status` to see the current time label, family and pixel size.

The layouts are original Tunix designs. Visual references include
[Noctalia](https://github.com/noctalia-dev/noctalia-shell),
[DankMaterialShell](https://github.com/AvengeMedia/DankMaterialShell) and
[Caelestia](https://github.com/caelestia-dots/shell). Their complete Linux
configurations have additional service and compositor dependencies.

Use **TVVT Settings** in the dashboard to change the shared accent, window
decorations and terminal. Waybar's stylesheet setting affects Waybar only.

## Use the panel

| Control | Action |
| --- | --- |
| Tunix mark | Left-click for the [launcher](launcher.md) on this monitor. Right-click opens a terminal. |
| Grid | Show the compositor overview. |
| Workspace | Click to activate. Use the wheel to cycle on this output. |
| Window | Click to minimize the active task or activate another. Right-click toggles maximize. Middle-click closes it. Scroll through crowded lists. |
| Clock | Browse months with the arrows. **Today** returns to the local date. |
| CPU or memory | Open System Monitor for CPU, RAM and root storage. The eight busiest visible tasks show PID, CPU and resident memory. A full logical processor counts as 100%. |
| Network | Inspect interfaces, link status, MTU, MAC, IPv4 and IPv6 addresses and frame counters. Click **Refresh** for a new reading. |
| Sliders | Open session controls and settings. On narrow panels this menu also links to the individual views. |
| Tray icon | Click for the primary action, middle-click for the secondary action or right-click for a menu when supplied. |
| Notifications | See recent messages in the bar. Open the dashboard for actions and dismissal. |
| Speaker | Click for the playback device, mute button and volume slider. Scroll on the speaker to adjust in five percent steps. |
| Microphone | Appears during recording. Click to revoke microphone access for this login. See [Sound settings and permissions](audio.md). |
| Media player | Use the dashboard for MPRIS play/pause, previous and next where the player supports them. |
| USB filesystem | Use the dashboard to request read-only, writable or unmount. Confirm the compositor prompt with **Alt+Y** or cancel with **Escape**. |
| Run, Terminal, Tile | Open the launcher, start a terminal or toggle stacking and binary tiling. |
| Sharing | Open the compositor's [capture review](tvvt-session.md#capture-and-revocation). The panel receives no frame or capture grant. |
| Lock screen | Lock immediately through the compositor. Choose the prompt style in TVVT Settings. The shell never reads a password or unlocks the seat. |
| Log out | Click again to confirm. |

Each panel has its own layer. Tasks follow their monitor. Fullscreen covers
ordinary panels. The compositor reclaims reservations when the shell exits. The Big Terminal stays attached to its monitor across workspace
changes. **Super+Space** and **Super+L** remain compositor bindings.

### Desktop services

The [login bus](desktop-bus.md) supplies notifications, tray items and
player controls. One panel process owns the models across every monitor.
A replacement notification updates its existing entry. Persistent and
critical notifications stay available after the temporary banner closes.

A missing login bus leaves the panel, terminal and window controls usable.
Qt caches its default connection, including a failed first attempt. While
disconnected, the panel probes with a separate connection off the GUI thread.
Retries back off from 250 ms to 30 s. Once the broker accepts connections,
the compositor relaunches just the panel. Providers must publish their names
again. The panel does no periodic bus checks while connected.

The system bus supplies [removable volumes](desktop-bus.md#storage-objects-and-permissions).
If its provider changes, the panel discards pending controls and reconciles
a new snapshot. To unplug safely, close files and unmount each volume
successfully. Approval is limited to the [active physical login](storage-capabilities.md#interactive-removable-media).

## Build a custom panel

Run `startwayland --desktop --panel /absolute/path/to/launcher` from a physical
login. Have the launcher exec `/usr/bin/quickshell -p /absolute/path/to/shell.qml`.
A normal Quickshell invocation inside the desktop opens a public connection.
Only the panel connection inherits the [private registry](tvvt-session.md#launching-a-panel).

- See [Qt 6 and native QML](qt6.md) for the `Tunix.System` models.
- The bundled entry point is `/usr/share/tvvt-shell/shell.qml`. Its compiled
  components live in the `Tunix.Shell` import. The source is in
  `userspace/programs/tvvt-shell/panel/`.
- Local IPC exposes status, theme selection and opening the editor. The
  [widget interface](tvvt-widgets.md) runs trusted QML directly in the shell by default.
- If the panel fails before mapping a layer, the supervisor allows a software
  retry. The session stays available during panel replacement. If a custom
  configuration keeps failing, return to a VT and select Waybar or no panel.
