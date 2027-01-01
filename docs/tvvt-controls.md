# Desktop controls and shortcuts {#tvvt_controls}

The native [TVVT desktop](tvvt.md) starts in stacking mode. Each monitor has
its own panel reservations, active workspace and fullscreen window. The
optional [Big Terminal](tvvtt.md) stays on that monitor across workspace
changes. It never fills a workspace or appears in the taskbar.

## Getting around

| Default | Action |
| --- | --- |
| Super+Space | Open the [launcher](launcher.md). Search by name or type `>` before a shell command. |
| Super+Enter | Open a new terminal window. |
| Super+E | Open the home directory in [Files](file-manager.md). |
| Super+Shift+E | Toggle [panel editing](tvvt-shell.md#edit-the-desktop) on the focused display. The action name is `edit-panels`. |
| Super+Escape | Raise or lower this monitor's Big Terminal. |
| Alt+Tab / Alt+Shift+Tab | Cycle windows in either direction. |
| Super+1 … 9 | Select a workspace by its current number. Hold Shift to send a window there. |
| Super+Page Up / Page Down | Go to the adjacent workspace. Hold Shift to send a window. This reaches workspaces beyond 9. |
| Super+Shift+Arrow | Move the focused window to another monitor. |
| Super+W | Show or dismiss the overview. |
| Super+M / Super+H / Super+F | Maximize, minimize or toggle fullscreen. |
| Volume up / down / mute | Adjust the [default sound output](audio.md) or toggle mute. |
| Alt+F4 | Ask the focused application window to close. |
| Super+L / Super+Shift+Q | Lock or log out. |
| Ctrl+Alt+F12 | Switch between graphics and the text VT. At the login prompt this requests text login. |
| Ctrl+Alt+Backspace | Exit a running desktop even with broken bindings or a missing panel. |

Each monitor keeps an empty workspace at the end. Move a window there to
create another. Empty workspaces disappear after use unless named or pinned.
When a monitor disappears, its workspaces move to a surviving monitor.
Detached Big Terminals keep their own PTYs for reconnection.

## Displays and scaling

Open **TVVT Settings → Display** or run `tvvt-settings --page display`.
Choose **Identify** to match the numbered rectangles to your screens. Select
a rectangle or use the **Display** list, which also includes inactive outputs.

| Control | Effect |
| --- | --- |
| Display role | Choose one **Primary display**. **Extend desktop** gives another screen its own workspace, panel and optional terminal. **Mirror primary** fits the primary image with black margins. **Turn off** requires driver support for blanking. |
| Resolution and refresh rate | Select a mode offered by the driver. **Custom** accepts a pixel size on virtual displays that support it. **Automatic** leaves timing to the provider. |
| Orientation | Rotate a screen by a quarter, half or three-quarter turn. |
| Scale | Choose **100%, 125%, 150%, 175%, 200% or 250%** per independent display. At 200% a 3840×2160 screen has a 1920×1080 workspace and still scans out all its pixels. |
| Legacy X11 apps | **Scaled by TVVT** follows each display. **Applications scale themselves** uses one reference DPI for the whole X desktop. [X11 scaling](xwayland.md#x11-scaling) explains the tradeoff. |

Drag the rectangles to match your desk. Edges snap together so the pointer
can cross between screens. **Arrange automatically** puts them in a row.
**Reload** discards edits. Without a saved layout, TVVT starts in a row by
default. `TVVT_MONITOR_LAYOUT=column startwayland` stacks the monitors.
`row-reverse` and `column-reverse` reverse the initial order.

1. Select **Apply** and approve the preview with **Alt+Y**.
2. Check each screen. Press **Alt+Y** again to keep the layout or **Escape**
   to revert. If the screen goes dark, wait 15 seconds.
3. TVVT remembers confirmed choices for this combination of displays.
   Settings reports when it can apply a layout only for the current session.

Closing Settings during a preview cancels it. If the compositor stops
responding during the switch, the display service requests a return to the
console after 20 seconds. If the last independent display disappears, TVVT
can bring back a connected mirror or disabled screen.

## Overview

In the overview, click a window or press Enter to open it. Escape backs out.
Drag a thumbnail onto a workspace to move the window.

| Overview keys | Select | With Shift |
| --- | --- | --- |
| Left / Right | Adjacent workspace | Send window |
| Page Up / Page Down | Another monitor | Send window |
| Tab | Next window | Previous window |
| Up / Down | Previous or next window | Same |

## Arranging windows

Drag a title bar to move a window. Drag an edge or corner to resize it.
Dragging near an edge shows a snap preview. Maximized and tiled windows
use the panel-adjusted area. A fullscreen window covers its panel.
Floating windows fit the new work area when moved to a smaller monitor
and regain their preferred size when moved back. If an application's minimum
size exceeds the work area, the top left stays within reach.

| Default | Action |
| --- | --- |
| Super+Arrow | Tile to a half of the available area. |
| Super+Ctrl+Home / Page Up | Top left / top right quarter. |
| Super+Ctrl+End / Page Down | Bottom left / bottom right quarter. |
| Super+B | Toggle this workspace between stacking and binary tiling. |
| Super+V | Toggle split orientation. |
| Super+minus / Super+equal | Reduce or increase the split by five percentage points. |
| Super+X | Swap split children. |
| Super+Shift+F | Toggle a floating exception. |

## Personal bindings

Open **TVVT Settings → Shortcuts** or run `tvvt-settings --page shortcuts`.
Press **Ctrl+F** to filter by action or key and double-click a row.
Press a combination or select **Manual entry** and type an unshifted
XKB chord, for example `Super+Ctrl+e`. If the desktop
already consumes that combination, enter it by name. Disable a conflicting
binding first. **Apply** updates the running session. The emergency exit
and physical VT switch stay reserved.

`tvvt-wc --defaults` prints the shipped bindings. Override individual chords in
`$XDG_CONFIG_HOME/tvvt-wc/shortcuts.conf` or `~/.config/tvvt-wc/shortcuts.conf`.
Match the unshifted XKB key name with any of `Super`, `Alt`, `Shift` and `Ctrl`.
Blank lines and lines starting with `#` are ignored.

```text
Super+h = off
Super+g = snap 0,0,65,100
Super+Shift+g = snap restore
Super+p = pin-workspace
Super+Shift+n = rename-workspace Projects
Super+Ctrl+a = exec tvvt-settings
Super+Ctrl+b = notify bookmarks
Super+Ctrl+d = restore-defaults
Super+Ctrl+v = monitor-layout column
Super+Ctrl+h = monitor-layout row
```

Run `tvvt-wc --check-config FILE` and press **Super+Shift+R** to reload.
A duplicate user binding or invalid action rejects the entire replacement.
`restore-defaults` resets live bindings and leaves the file intact. If startup
configuration fails, the compositor uses the defaults. The recovery chord
Ctrl+Alt+Backspace is reserved. Physical VT switching stays outside the keymap.

| Personal bindings | Effect |
| --- | --- |
| `off` | Remove the chord, including a built-in one. |
| `reload`, `restore-defaults` | Re-read the file or restore the built-in map for this session. |
| `exec` | Run a local command line. Treat this file like a shell startup file. |
| `notify` | User-defined action name. A focused application can request approval to receive this action. |
| `revoke-actions` | Withdraw previously approved action subscriptions. Reload also withdraws them. |

The panel can request desktop actions through its [private connection](tvvt-session.md#shell-state).
Only local bindings can run arbitrary commands or send a named notification.

| Desktop action | Arguments and scope |
| --- | --- |
| `terminal`, `toggle-terminal` | Open a terminal window or raise or lower the Big Terminal. |
| `files`, `launcher` | Open the login’s home directory or show the launcher on the active monitor. |
| `cycle`, `cycle-reverse`, `overview` | Navigate windows or toggle the overview. |
| `close`, `fullscreen`, `maximize`, `minimize` | Act on the focused window. |
| `workspace`, `move-workspace` | `previous`, `next` or a positive workspace number on this monitor |
| `move-monitor` | Send a window to the monitor to the `left`, `right`, `up` or `down`. |
| `monitor-layout` | Arrange monitors in a `row`, `column`, `row-reverse` or `column-reverse` layout. |
| `pin-workspace`, `rename-workspace` | Toggle pinned status or supply a name. Rename with no argument clears the name. |
| `layout`, `split` | `stacking` / `binary` or `horizontal` / `vertical`. Both accept `toggle`. |
| `floating`, `swap` | Toggle a floating exception or swap the two children of the current split. |
| `ratio` | Percentage from 1 through 99. Prefix with `+` or `-` for a relative change. Client size hints constrain the result. |
| `snap` | Direction, corner, `restore`, or `x,y,width,height` in whole percentages of the work area |
| `scale`, `rotate` | Output scale in percent or rotation in degrees (0, 90, 180, 270) |
| `power` | `off` requests blanking. Input wakes the output. `on` resumes it. |
| `lock-style` | Pick `console`, `night` or `light` for the next unlock prompt. |
| `lock`, `logout` | Request the trusted locker or end the session. |
| `screenshot`, `region`, `sharing` | Save the output, select a rectangle or review capture grants. |

## Lock, blank and resume

The native greeter asks for the current account's password on unlock.
A default `make demo` image uses an empty root password, so anyone at the
console can unlock it by pressing Enter. Set a password with `passwd` or
boot with `DEMO_LOGIN_POLICY=graphical` to create a regular administrator.

Configure idle timeouts in seconds in the environment that starts the desktop.
Unset timeouts leave manual control. For example, from a local text login run
`TVVT_BLANK_SECONDS=300 TVVT_LOCK_SECONDS=600 TVVT_LOCK_STYLE=night startwayland`.
Choose `console`, `night` or `light`. Without this override, tvvt-wc uses the account’s
**TVVT Settings → Appearance → Lock screen** setting (Night by default), even without a
panel. A panel can request a different style
without seeing credentials. A visible application may inhibit idle actions.
Manual lock takes precedence.

## Screenshots and sharing

| Control | Result |
| --- | --- |
| Print Screen | Save the current output as a PNG under `$HOME/Pictures`. |
| Super+Shift+S | Select a rectangle. Escape cancels. |
| Alt+Y / Alt+S / Escape at the capture prompt | Allow one frame, allow a stream or deny the request. |
| Super+Shift+P or **TVVT Settings → Sharing → Review shares** | Review sharing. Tab advances, Alt+Y stops a grant, Escape closes the dialog. |

Each approval covers one requester and one output configuration. Changing
the source or locking the session ends access. See the
[session interfaces](tvvt-session.md) for the protocol and recovery rules.
