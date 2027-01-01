# TVVT desktop {#tvvt_terminal}

TVVT (Tunix Virtual VT) is the graphical session. It combines a stacking and tiling Wayland
compositor, a replaceable panel and an optional terminal behind the windows.
It runs independently of Hyprland.

`make demo` opens the graphical greeter. Log in as `root` with an empty
password to start [Quickshell](tvvt-shell.md) and the Big Terminal running zsh.
The greeter presents a white `login: ` prompt on black and hides password
input. Use `DEMO_LOGIN_POLICY=graphical` to try first-administrator setup or
`DEMO_LOGIN_POLICY=demo` for a text login.

Try **Super+Enter** for a terminal window, **Super+E** for [Files](file-manager.md),
**Super+Space** for the [launcher](launcher.md),
**Super+W** for the overview and **Super+L** to lock. Use **Super+Shift+Q**
to log out. Run `shutdown` or `reboot` for [system power control](power.md).

| Component | Executable | Package |
| --- | --- | --- |
| Wayland compositor and window manager | `tvvt-wc` | `tunix-desktop` |
| [Local X11 compatibility](xwayland.md) | `Xwayland`, started on demand | `xwayland` |
| Big Terminal and standalone terminals | `tvvtt` | `tunix-compositor` |
| Base compositor for dedicated sessions and tests | `twc` | `tunix-compositor` |
| Default [Quickshell panel and taskbar](tvvt-shell.md) | `tvvt-shell` | `tvvt-shell` and `quickshell` |
| File manager | `pcmanfm-qt` | `pcmanfm-qt` |
| Scriptable chooser | `tvvt-menu` | `tvvt-menu` |
| Minimalist panel | `waybar` | `waybar` |
| TVVT Settings | `tvvt-settings` | `tunix-appearance` |

Existing scripts can still invoke `tunix-desktop`, `tvvt` and
`tunix-compositor`. They resolve to `tvvt-wc`, `tvvtt` and `twc` respectively.
Package names, terminal identity and saved preference paths remain stable.

## wlroots desktop

From a foreground text login, use one of these commands.

| Command | Result |
| --- | --- |
| `startwayland` | Start the selected desktop. Fresh demo images default to Pixman and Quickshell's Vector layout. |
| `TVVT_PANEL=waybar startwayland` | Run Waybar for one login from the foreground VT. |
| `startwayland --gpu` | Native EGL desktop on a compatible provider. For VirGL use `make -j32 demo QEMU_VIRGL=1 DEMO_LOGIN_POLICY=demo`. |
| `startwayland --desktop` | Desktop without a panel |
| `startwayland --desktop --no-terminal --panel /usr/bin/waybar` | Waybar over a plain background. The command-line switch disables the Big Terminal for this session. |
| `startwayland --terminal-only` | Dedicated fullscreen terminal in `twc` |

Run `tvvt-wc` within a Wayland session for the nested Pixman backend.
SDL 2 clients can use shared memory or, on native EGL, GLES through Mesa.
The default pointer theme is [Vimix](https://github.com/vinceliuice/Vimix-cursors).
`XCURSOR_THEME` and `XCURSOR_SIZE` override the defaults. An explicit
**Mouse pointer** choice in TVVT Settings takes precedence over the environment.

To change resolution, scale, rotation or the monitor arrangement, open
[TVVT Settings → Display](tvvt-controls.md#displays-and-scaling).
For a second virtual monitor, run
`make -j32 demo QEMU_GPU_OUTPUTS=1920x1080,1280x800`. The comma-separated
list describes the screens on one virtual GPU. Each gets a workspace stack
and, when enabled, its own Big Terminal. Press **Super+Enter** and then
**Super+Shift+Right** to move a terminal window to the second screen.
The multi-monitor demo uses a relative USB mouse. Click in the viewer to
capture the pointer and use QEMU's release shortcut to return it to the host.
The single-display demo uses an absolute USB tablet. Both commands recreate
the demo disk.

| Guide | Contents |
| --- | --- |
| [Desktop controls](tvvt-controls.md) | Outputs, workspaces, shortcuts, layouts, locking and sharing |
| [Quickshell](tvvt-shell.md) | Panel layouts, taskbar, dashboard and per-account selection |
| [Terminal](tvvtt.md) | PTYs, mouse reporting, text selection, colors, fonts and history |
| [Session interfaces](tvvt-session.md) | Authority, shell protocol, presentation and recovery |
| [Validation](tvvt-validation.md) | VM tests, package upgrades, latency and rendering measurements |

## Appearance

Open **TVVT Settings** from the dashboard, launcher or terminal
(`tvvt-settings`). The old command `tunix-appearance` still works.
Use **Ctrl+Page Up** or **Ctrl+Page Down** to cycle through the pages.
**Apply** saves personal preferences and refreshes the desktop.
**Date & Time** and **User Management** each require their own unlock.

| Page | Controls |
| --- | --- |
| Appearance | Choose the shell layout, lock screen, panel, icons, pointer, fonts, accent, frame and motion preferences. |
| Big Terminal | Show or hide the terminal. Set its typeface, pixel size, colors, bold style, antialiasing, cursor and blinking. Zero MiB disables scrollback. |
| Launcher | Enable [search providers](launcher.md), remember launches or clear history. |
| Shortcuts | Change [desktop and terminal bindings](tvvt-controls.md#personal-bindings). |
| Sharing | Open **Review shares** to inspect and revoke capture grants. Only the compositor handles the decision. |
| Date & Time | [Change the system time zone, clock, 12/24-hour display and network time](fast-clock.md#date-and-time-settings). |
| User Management | [Create and manage local users](multi-user.md#add-a-desktop-administrator), reset passwords and grant administrator access. |

### Fonts

**Appearance → Fonts** previews the installed scalable text families
reported by Fontconfig. Reopen Settings after installing a font.
The demo includes DejaVu Sans, Serif and Sans Mono alongside Inter and Fira Code.

| Control | Where it applies |
| --- | --- |
| UI font | Qt, GTK 3 and the Quickshell panel. **Follow shell** uses Fira Code in Vector and Inter in Orbit and Bloom. Applications can override this choice. |
| Monospace | Qt's fixed-width default, independent of the UI family and size. |
| Big Terminal → Typeface | An installed fixed-width face or a custom font file. The terminal opens the first face in the file with FreeType. |

The UI and monospace sizes range from 8 to 32 logical pixels. The terminal manages its own
cell size. Changing it resizes the grid and signals the foreground job
through its PTY. Reducing the scrollback budget evicts the oldest rows.

### Application colors and controls

In **Appearance → Application colors and controls**, select the swatch beside
a role to preview a color. **Follow theme** restores just that role. Explicit
colors survive shell theme changes. **Apply** publishes the palette to the
shell, Qt and GTK 3.

| Role | Where it appears |
| --- | --- |
| Window background | Windows and panel surfaces |
| Fields and buttons | Entry fields and buttons |
| Text and secondary text | Foreground and secondary or disabled labels |
| Borders | Dividers and outlines |
| Alerts | Shell warnings and GTK error labels |

**Binary controls** switches standard Qt Widgets and GTK 3 checkboxes
between check marks and switch indicators. The keyboard and accessibility
behavior stays the same. Radio buttons, mixed states and custom application
controls can retain their own appearance.

### Frames and themes

| Frame style | Appearance |
| --- | --- |
| Trace | The default. A one-pixel outline, low-profile title bar, and square GTK controls. |
| Vector | Two-pixel outlines, angled details on compositor-drawn titles, and compact GTK headers. |
| Classic | The legacy TVVT frame geometry and GTK control spacing. |

Settings discovers icon themes with an `index.theme` file and cursor
themes containing `cursors/left_ptr` under `~/.icons` and the XDG data
directories' `icons` subdirectories. Reopen Settings after installing a
theme. **Follow shell** chooses Papirus for Bloom and Papirus Dark for
the dark palettes.

GTK 3 reads the same palette roles, font choice and pointer selection
when the compositor publishes an update. Application and user CSS can
override these roles. Qt, Quickshell and GTK use the same icon theme
under `/usr/share/icons`. GTK loads the SVG renderer on demand. Themes
can inherit icons from their parent and applications can bundle their
own artwork.
Applications that supply their own cursor images may need a restart.

The accent colors active window outlines, both panels, and GTK 3
selection, focus and action controls. It updates open windows. GTK 3 applies
the selected frame style to its own title bars. Other toolkits that draw
their own title bars control their appearance.

**Panel at login** lists installed panels, no panel and the system
default. This changes the same [account preference](tvvt-shell.md#try-it)
as `tvvt-shell --select`. The running panel stays connected.
Choose **Edit panels and widgets** to [customize the live desktop](tvvt-shell.md#edit-the-desktop).
The Qt settings window previews the selected shell palette and accent.
Apply also updates the running Quickshell panel. Select **Night**, **Light**
or **Console** for the next unlock prompt. The compositor reads this preference
even when the panel is disabled.

Other preferences are stored in `$XDG_CONFIG_HOME/tunix-desktop/appearance.conf` or
`~/.config/tunix-desktop/appearance.conf`. Set `frame_style=classic`, `trace`,
or `vector` and use `accent=#RRGGBB` for a custom accent. Terminal settings in
that file use a `terminal.` prefix and override the corresponding [terminal settings](tvvtt.md#fonts-history-and-colors). **Defaults**
loads the shipped controls so you can review them before applying.

Use `big_terminal=off` to keep a plain background, `shadows=off` to remove
frame shadows and `reduced_motion=on` to skip transitions. Turning off the
background at runtime hides existing terminals. Re-enable it to resume them.

## Waybar

Waybar reads `/etc/xdg/waybar/config.jsonc` and `style.css` by default.
Personal files under `~/.config/waybar` override those defaults. The TVVT Settings
presets select only the stylesheet and retain Waybar's module layout and
configuration. The panel shares the desktop's Wayland pointer, keyboard, and
clipboard protocols.

| Module | Tunix behavior |
| --- | --- |
| `wlr/taskbar` | Activate, minimize, or close application windows. |
| `cpu` | Interval utilization across logical CPUs, from native per-CPU accounting. |
| `memory` | Active RAM use. The tooltip includes the file cache and available memory. |
| `disk` | Root filesystem use via `statvfs`. Set `paths` to monitor additional mounts. |
| `network` | Address and interface information from the session's network context. Optionally specify an `interface` name. |
| `user` | The current login name and a tooltip with uptime. |
| `clock` | Local date and time. Hover for the calendar and scroll to change months. |
| `custom/appearance` | Open the Qt settings app. |

CPU, memory and network sampling run off the GTK thread. The clock's numeric
format uses the C locale while GTK and TVVT use the account's UTF-8 locale.
The appearance protocol sends a reload request to the current compositor.
The terminal and panel receive their private updates through their existing
connections. Version 2 also publishes frame style and accent to local Wayland
clients that bind the protocol. The compositor repeats this event on
each reload, even if only key bindings or theme assets changed. Windowed
terminals and GTK 3 read the updated preferences on their Wayland loops.

## Window frame theme

The compositor reads `/etc/tunix-desktop.conf` and then
`$HOME/.config/tunix-desktop/theme` at session startup. Set one value per line
with no spaces around `=`. A user's theme overrides individual system defaults.
Select Classic for custom border and title heights. Trace and Vector supply
their own dimensions.

| Key | Value | Example |
| --- | --- | --- |
| `active`, `inactive` | Focused and unfocused frame colors in `#RRGGBB` | `active=#314762` |
| `border` | Border width in pixels, from 1 to 16 | `border=3` |
| `title_height` | Title-bar height in pixels, from 16 to 96 | `title_height=26` |
| `buttons` | Left-to-right permutation of `-` for minimize, `+` for maximize/restore, and `x` for close | `buttons=-+x` |
| `font` | Absolute path to a FreeType-readable title font | `font=/usr/share/fonts/truetype/firacode/FiraCode-Regular.ttf` |
