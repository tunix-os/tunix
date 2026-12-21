# Search and launch {#tvvt_launcher}

Press **Super+Space** on the active monitor or click the Tunix mark on any
panel. Start typing immediately. The compositor holds the first keystrokes
while the search window opens. Click outside or press **Escape** to dismiss it.

## What you can find

| Type | Enter | Shift+Enter or right-click |
| --- | --- | --- |
| `files`, `appe` or part of a name | Open the application | Request a new window if the application offers that action |
| `@editor` or just `@` | Focus a matching window | |
| `>htop` | Run the command in a new terminal | Run without a terminal |
| `=1920/16` | Copy **120** to the clipboard | |
| `theme`, `font`, `launcher`, `shortcuts`, `sharing`, `timezone`, `user management` | Open that page in TVVT Settings | |
| `~/Documents/` or `/etc/fst` | Open a folder or its selected item with the default handler | Reveal it in [Files](file-manager.md) |
| `workspace 2` | Switch workspace on the selected output | |
| `lock` | Lock the session immediately | |
| `logout`, `reboot`, `power off` | Review, then **Ctrl+Enter** to confirm. Reboot and power off require a root login. | |

Only a leading `>` asks a shell to interpret your text. This runs
`/bin/sh -c` as your login user. Calculator expressions support parentheses,
decimal and scientific notation, `+`, `-`, `*`, `/`, `%` and right-associative
`^`. A nonfinite or incomplete expression produces no selectable result.

## Moving through results

| Input | Effect |
| --- | --- |
| Up, Down, Page Up, Page Down or scroll wheel | Navigate the full list. Click a row to select it. |
| Tab | Complete a path or move to the next row |
| Shift+Tab | Select the preceding row |
| Ctrl+L | Start browsing your home directory |
| Ctrl+P or the pin icon | Pin or unpin the selected application |
| Ctrl+R | Reload preferences and rescan |
| Ctrl+, or the sliders icon | Open the Launcher page in TVVT Settings |

Paths starting with `./` and `../` are relative to your home directory.
Only the requested directory is scanned. Type a leading dot in the last
component to include hidden items. Spaces need no quoting. A trailing slash
offers the folder itself first.

With an empty search, pins appear in pin order, followed by recently used
applications and the remaining catalog. Search favors exact names, prefixes
and word boundaries, then shorter gaps between matching letters. Desktop
keywords and executable names can also match. Pins and frequent use break
close ties. An exact name wins over an often-used fuzzy match.

## Preferences and history

Use **TVVT Settings → Launcher** to change providers or forget usage. Disabling
a provider removes its results from search. You can always open TVVT Settings
directly with `tvvt-settings --page launcher`.

| XDG file | Contents |
| --- | --- |
| `~/.config/tvvt-shell/launcher.ini` | Boolean entries in `[Providers]` for `applications`, `windows`, `commands`, `calculator`, `settings`, `files`, `workspaces` and `power`. The `[History]` section has a `Remember` switch. All default to true. |
| `~/.local/state/tvvt-shell/launcher.json` | Pins, launch counts and last-use times by desktop ID. Clearing history retains pins. |

The state file is private to the login and replaced atomically. Ordinary
writeback can lose the latest change on power failure. Queries, commands,
file paths and window titles stay out of this file.

## A chooser for scripts

```sh
printf '%s\n' 'Red' 'Green' 'Blue' | tvvt-menu -i -p 'Choose a color'
```

`tvvt-menu` is a standalone Qt client. It reads UTF-8 lines, offers fuzzy
search, and prints just the chosen original line. It never executes input.
Use `-i` for case-insensitive search, `-p` for the prompt and `-l` for the
preferred number of visible rows. `--index` prints the original zero-based
line number, useful when labels repeat. Exit status is 0 for a selection,
1 for cancellation or empty input and 2 for bad options or I/O failure.

## Session and worker boundaries

| Owner | Responsibility |
| --- | --- |
| `tvvt-wc` | Select the output, hold focus and issue a serial to the private [panel interface](tvvt-session.md#shell-state). Check the serial, mapped surface and keyboard focus before accepting an action. |
| Quickshell | Draw rows and keep one active query. Dispatch the chosen action after acknowledgment. Clipboard selection is set while the launcher still has focus. |
| `Tunix.System` | Publish immutable indexes from workers. Superseded queries cancel and the latest text wins. Watch XDG folders and the current file location with inotify. |
| `/usr/libexec/tvvt-launch` | Use GIO to read desktop entries in a batch. Resolve the selected ID again before activating it. Apply user overrides, visibility rules, desktop actions and Exec field codes. |
| Applications | Open their own ordinary Wayland connections. The panel socket and its private globals stay with the panel. |

To keep warm opens fast, the shell retains one Wayland surface on the last
monitor. A dismissed overlay is absent from composition and hit testing.
Reopening waits for Qt Quick to synchronize and submit a new frame. The
compositor checks the connection, monitor, surface and opening serial
before restoring input. Switching monitors creates a new layer. Older
v3 compositors also use a new layer for every opening.

Qt marks descriptors above standard error close-on-exec in the fork child
with [close_range](vfs.md). Application and catalog helper environments
also omit the panel's private socket and recovery settings.

Loss of the output, shell exit, lock or a trusted prompt cancels the opening.
If the panel fails to map in time, held keys are discarded. Without a
subscribed panel **Super+Space** opens the compositor's simple command prompt.

## Validation

Run `make -j32 test-launcher` to exercise providers, two monitors, private
connection isolation, panel recovery, locking and script selection.
`make -j32 benchmark-launcher` adds 10,000 desktop entries and writes
`launcher-samples.json` and `launcher-benchmark.json` under the test results.
Choose `TVVT_NATIVE_RENDERER=pixman` or `egl`.

| Metric | Guest monotonic interval |
| --- | --- |
| Open | Compositor request to admission of a new or refreshed layer |
| Model | Forwarded key to publication of results for that prefix |
| Buffer | Forwarded key to first launcher buffer submitted after publication. This is a redraw proxy and excludes scanout. |
| Accept | Enter to compositor approval of the selection |
| Client | Approval through GIO activation to the test client's first mapped toplevel |
| Application | Enter to the test client's first mapped toplevel |
| Panel memory | Resident bytes for the whole Quickshell process before opening, after warm use and with the large catalog |

The benchmark records event times, query lengths and result counts. It does
not record keystroke values or query text. The cold opening and asynchronous
index scan are reported separately.

### Reference run

The Ryzen 9950X ran two KVM vCPUs on separate cores in one LLC with
8 GiB of guest RAM, MWAITX and production LTO. QEMU and host rendering
helpers used the other LLC. Each row below is one login. The small catalog
has six entries. The stress pass adds 10,000 generated desktop files.
Times are **median / p95 in milliseconds**.

| Renderer and catalog | Warm open | Key to model | Key to buffer | Enter to test window |
| --- | --- | --- | --- | --- |
| Pixman, small | 8.5 / 17.8 | 0.4 / 1.1 | 5.0 / 17.1 | 76 / 83 |
| Pixman, large | 4.1 / 8.1 | 2.0 / 3.4 | 10.9 / 18.9 | 78 / 91 |
| EGL, small | 7.1 / 15.0 | 0.4 / 4.3 | 7.8 / 18.6 | 75 / 85 |
| EGL, large | 9.4 / 12.0 | 2.4 / 4.8 | 10.1 / 18.5 | 85 / 93 |

The small and large passes cover 12 and 13 warm openings, 90 and 128
published prefixes and six and seven client launches respectively. The
short open and launch series make p95 the maximum. The large pass runs
second, so differences include cache warming.

With the large catalog, 28 of 128 prefixes on Pixman and 15 of 128 on EGL
took longer than a 60 Hz frame to reach a buffer. All 256 large-catalog
searches published their results within 7.6 ms. The longest buffer delay
across both catalogs was 44.2 ms on EGL for the first typed character in
a small-catalog opening. An earlier run also saw 49 ms on that path.

| Renderer | First open | Large index scan | Panel RSS before / warm / large |
| --- | --- | --- | --- |
| Pixman | 13.9 ms | 401 ms | 43 / 57 / 64 MiB |
| EGL | 41.5 ms | 418 ms | 61 / 83 / 92 MiB |

The panel keeps serving the previous index during a rescan. Selecting an
application resolves one desktop ID against the current XDG search path.
The activation helper avoids rereading unrelated desktop files.
