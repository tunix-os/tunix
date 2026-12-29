# X11 applications on TVVT {#xwayland_guide}

In the [TVVT desktop](tvvt.md), run `xterm`, `xclock` or `xeyes` from the
Big Terminal. The first connection starts Xwayland. Each managed X window
has its own taskbar entry and participates in the usual desktop shortcuts,
workspaces, tiling and overview.

These programs are native Tunix executables linked with Xlib or XCB.
Xwayland implements the X11 display protocol. It does not load binaries
from another OS.

## Choosing a session

| Command from a foreground console login | Result |
| --- | --- |
| `startwayland` | TVVT with the configured panel, Wayland and on-demand X11 |
| `startwayland --gpu` | The same window types, with accelerated composition on a capable provider |
| `startwayland --desktop --no-xwayland` | TVVT without an X display or panel. Add `--panel /usr/bin/tvvt-shell` for Quickshell. |
| `startwayland --terminal-only` | The smaller `twc` session with a single terminal |

The X server draws in software and presents Wayland shared-memory buffers.
EGL can accelerate composition of those windows. The X server has no
Glamor, DRI3 or GLX support. Choose native Wayland and EGL for accelerated
graphics. See [rendering and presentation](graphics-render-plan.md).

## Inspecting a running desktop

| Command | What to look for |
| --- | --- |
| `echo "$DISPLAY"` | A local display number assigned to this session. Do not assume `:0`. |
| `xauth info` | The session's private authority file and entry count |
| `xdpyinfo` | Server information, visuals and available X extensions |
| `xrandr --query` | Logical outputs advertised to X clients. Configure physical monitors through [TVVT](tvvt-controls.md). |
| `xprop -root _NET_WORKAREA _NET_CLIENT_LIST` | The X root's usable bounds and managed windows |
| `xev -event keyboard` | Keys delivered to the focused X test window |
| `x11perf -repeat 1 -reps 128 -putimage100 -shmput100` | Conventional image uploads and shared-memory uploads |

When a program cannot open its display, check `DISPLAY` and `XAUTHORITY`
inside the graphical login. Run the client as the logged-in user. A login
on another VT or an SSH shell has its own environment.

On an older installation, check `ls -ld /tmp/.X11-unix` before starting
the first graphical login. If it is missing, run
`mkdir -m 1777 /tmp/.X11-unix` as root. Fresh images create this shared
socket directory automatically.

## Session ownership and recovery

* **At login**, `tvvt-wc` reserves a free X display and local sockets in
  `/tmp/.X11-unix`. It writes a random MIT-MAGIC-COOKIE-1 entry
  under the account's private `XDG_RUNTIME_DIR`. It shares the display number
  and file path with its applications and the login's D-Bus activation service.
* **On first use**, wlroots passes the listeners, a private Wayland connection
  and a window-manager connection to Xwayland. Only that Wayland client can
  bind the Xwayland pairing protocol. Ordinary clients cannot bind the
  compositor's private shell interface. The server has no TCP listener.
* **When the last X client disconnects**, the server exits after a ten-second
  grace period. The compositor keeps the listeners and cookie. If the server
  crashes, existing X clients lose their connections. The next connection
  can start a fresh server. Wayland clients stay connected.
* **At logout**, TVVT withdraws the display and removes the authority file.
  The session launcher also removes leftover cookies after a compositor crash.

**One X display is a shared trust domain.** Authorized X clients can interact
with each other through X11. Keep the cookie private. Use separate logins
when clients should not share an X display.

## Window manager and data transfers

| Boundary | Behavior |
| --- | --- |
| Windows | TVVT associates an X window with its current Wayland surface. Withdrawal ends that association. A later map can pair the same X ID with a new surface. |
| Placement | Normal windows use the desktop's decorations and layout. The X adapter translates root coordinates, size increments, transient parents and state changes. Override-redirect menus follow their owner without a separate task. |
| Focus | ICCCM No Input windows leave the keyboard with the current client. A background X activation request cannot take focus from a native application or switch workspaces. |
| Outputs | RandR follows the Wayland layout. The X root can retain a larger extent after a scale or topology change. `_NET_WORKAREA` describes a bounding rectangle. TVVT places windows using each output's own usable area. |
| Clipboard | X access to the regular clipboard and the mouse selection (`PRIMARY`) requires X keyboard focus. They have separate owners. Large X selections use INCR handshakes with nonblocking writes to the receiver. |
| Drag and drop | X and Wayland clients exchange XDND offers. For X-to-Wayland copies TVVT validates a real seat grab and hit-tests the native destination. The bridge offers copy only in this direction. |
| Transport | Eligible streams use [direct Unix I/O](unix-direct.md). Ancillary descriptors retain kernel ordering. MIT-SHM supports both descriptor-backed and System V segments. The client must wait for server consumption before reusing pixels. |

## Building and testing

The `tunix-desktop` package pulls in Xwayland, `xkbcomp`, keyboard data and
bitmap fonts. The demo also includes the development headers. On smaller
installations, select the packages used by your client.

| Interface | Development package | `pkg-config` name |
| --- | --- | --- |
| Xlib | `libx11-dev` | `x11` |
| XCB | `libxcb1-dev` | `xcb` |
| Share an Xlib connection with XCB | `libx11-xcb-dev` | `x11-xcb` |
| MIT-SHM | `libxcb-shm0-dev` | `xcb-shm` |
| Read the active server keymap | `libxkbcommon-x11-dev` | `xkbcommon-x11` |

For example, link a shared image client with
`cc -o viewer viewer.c $(pkg-config --cflags --libs xcb xcb-shm)`.
See [host build requirements](ports.md#wayland-packages) for cross builds.

Run one VM target at a time. `test-xwayland` checks a standalone root window
and the rootless window manager inside a second compositor. It exercises a
failed launch, server replacement, idle exit and a Wayland-only session.
It compares the same pixel data and destination with and without MIT-SHM.
Timing ends at an X reply following the batch, before any guarantee of scanout.
`test-xwayland-desktop` exercises an actual graphical login and Quickshell.

```sh
make -j32 test-xwayland IOMMU_TEST_VENDOR=amd
make -j32 test-xwayland-desktop TVVT_NATIVE_RENDERER=pixman IOMMU_TEST_VENDOR=amd
make -j32 test-xwayland-desktop TVVT_NATIVE_RENDERER=egl IOMMU_TEST_VENDOR=intel
```
