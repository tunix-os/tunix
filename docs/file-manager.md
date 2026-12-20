# Files and PCManFM-Qt {#tvvt_files}

Press **Super+E** to browse your home directory. TVVT asks the login's
directory handler to open it. The demo selects
[PCManFM-Qt 2.5](https://github.com/lxqt/pcmanfm-qt/releases/tag/2.5.0).
Only its file manager runs. TVVT still owns the desktop, outputs and session.

## Everyday operations

| Action | How |
| --- | --- |
| Go to a directory | Ctrl+L, then a local path or a supported [GVfs location](gvfs.md) |
| Add a tab, window or bookmark | Ctrl+T, Ctrl+N or Ctrl+D |
| Toggle hidden files | Ctrl+H |
| Inspect a selection | Alt+Enter |
| Copy between windows | Drag the selection to the destination and choose Copy here |
| Recover a deleted file | Open Trash and choose Restore. Permanent deletion bypasses Trash. |
| Browse an archive | Open a supported local archive with Browse Archive. The GVfs mount is read-only. |
| Browse an SSH server | Enter `sftp://user@host/path` in the location bar. The SFTP backend uses OpenSSH. |
| Attach a volume | Select it in Places and approve the compositor prompt on the physical seat |
| Release it | Click the eject button and approve the unmount. A busy volume remains mounted. |

Places follows GIO volume changes. The desktop storage service resolves the
partition and mount identities again when it performs the operation.
A sidebar row grants no disk access. After removal the view can return home.
The session also offers recent items and Trash. Programs that need an
ordinary filename can use [the GVfs projection](gvfs.md). SMB and WebDAV
remain outside this port.

## Application interfaces

| Interface | Purpose |
| --- | --- |
| `xdg-open [--] FILE_OR_URI` | Open through GIO. Pass filenames as separate arguments. |
| `xdg-mime query filetype FILE` | Resolve the content type |
| `xdg-mime query default TYPE` | Look up the login's handler |
| `xdg-mime default APP.desktop TYPE ...` | Override associations for this account |
| `org.freedesktop.FileManager1` | On the session bus use `ShowItems`, `ShowFolders` or `ShowItemProperties` at `/org/freedesktop/FileManager1`. Pass an array of URIs and a startup ID. |

The XDG commands implement the forms above. TVVT provides defaults in
`/etc/xdg/tvvt-mimeapps.list`. A user's `mimeapps.list` takes precedence.
Geany handles plain text in the demo. A D-Bus request can start the manager
on demand. A reveal waits until the destination model has loaded and can
also select hidden files.

## Implementation and packages

| Component | Contract |
| --- | --- |
| `tunix-qt-theme` | A Qt platform theme supplies the TVVT palette, fonts and Papirus icons. It observes atomic configuration replacements. |
| `papirus-icon-theme` | Qt and GTK share scalable SVGs, relative aliases and lookup caches. Papirus Dark inherits common artwork from Papirus. |
| `libfm-qt6-18` | [libfm-qt](https://github.com/lxqt/libfm-qt/releases/tag/2.5.0) uses Qt's Wayland clipboard and drag-and-drop. GIO provides file operations and the volume model. |
| `libfm-qt6-dev`, `libexif-dev`, `lxqt2-build-tools` | Headers and build support for native consumers |
| `qt6-l10n-tools` | Native translation tools. Cross builds compile a separate pinned host `lrelease`. |
| `pcmanfm-qt-l10n`, `libfm-qt6-l10n` | Compiled application and library translations |

The Qt thread owns the default GLib context. Before sleeping it subscribes
to GLib's current descriptors and next deadline. A wakeup dispatches one
nonblocking iteration. This keeps modal dialogs responsive without an idle
polling timer or a competing thread calling widget code.

A worker enumerates local directories while the GUI thread sorts published
rows. It sends the first batch after about 8 ms, then groups updates at
36 ms intervals to reduce repeated layout work. End of directory always
flushes the last batch. Icon and thumbnail grids tell Qt that all cells
have the same size so it can skip measuring offscreen items.

Only one delivery can wait in the queue. A view opened mid-scan starts
with the published rows and subscribes to later batches. The model merges
monitor changes by path after enumeration and ignores retired workers.

For a large local folder, the proxy builds a temporary order as rows arrive.
Qt applies the final permutation once, preserving selections. A change to a
sort key during the scan falls back to a regular Qt sort. The order and
[VFS read windows](vfs.md) live only for the operations that need them.

## Validation

Run `make -j32 test-file-manager` for a logged-in session. Set
`TVVT_NATIVE_RENDERER=pixman` or `egl`. The test exercises session activation,
file selection, native drag-and-drop, image thumbnails, live updates,
Trash, bookmarks, archives, removable media and a palette change. It also
loads the shipped translation catalogs and tests a guest `lrelease` and
`lconvert` round trip.

`make -j32 benchmark-file-manager` uses a disposable 8 GiB root. Its
`files-benchmark.json` reports elapsed times and the longest interval between
GUI timer callbacks. The first pass measures the folder and proxy models
without a window. A second pass opens the icon view, scrolls to the last
row and checks hit testing and selection after zoom. First paint records a
Qt viewport event, before the compositor presents the buffer. Copy times
end at job completion, before a separate filesystem sync.

| Workload | What is checked |
| --- | --- |
| 100,000 files | Directory rename, first entry, ordering, selection across batches, reload and warm name-only scan |
| External create/delete burst | Every expected filename, including absences |
| 4,000 small copies | Contents of each destination |
| File over 2 GiB | In-flight cancellation followed by a full copy and marker verification |

### Reference run

One login per renderer on a Ryzen 9950X used two same-LLC KVM vCPUs, 8 GiB,
production LTO, MWAITX and an ext4 root. The native Linux reference ran the
same modified library, Qt version, test data and model checks on the same two
cores with an offscreen Qt backend and local GIO on XFS. The comparison
includes the different storage and virtualization costs.

| Elapsed time in ms | Tunix Pixman | Tunix EGL | Linux host |
| --- | ---: | ---: | ---: |
| First rows, 100,000 files | 15 | 15 | 10 |
| Entire sorted model | 2,072 | 2,040 | 533 |
| Longest 10 ms timer interval during model load | 22 | 29 | 33 |
| First icon viewport paint event | 74 | 81 | 11 |
| Icon view populated and scrolled to the last row | 2,304 | 2,392 | 534 |
| Longest 10 ms timer interval with the icon view | 41 | 52 | 36 |
| Warm readdir of all names | 100 | 100 | 2 |
| Copy 4,000 small files | 435 | 435 | 180 |

In the Pixman run, using uniform grid cells and grouping later updates
reduced viewport paints from 190 to 65 and the end-to-end view time from
3,493 to 2,304 ms. First paint changed from 67 to 74 ms.

| Guest resident memory | 100,000 files | After leaving the folder |
| --- | ---: | ---: |
| Model alone | 253 MiB | 25 MiB |
| With icon view | 266 MiB | 30 MiB |

The large transfer completed in 1.26–1.41 seconds on Tunix.
The fixture uses a sparse source, so its time includes filesystem-specific
copy behavior and cannot be converted into physical device throughput.

The first rows arrive quickly, but full enumeration remains more expensive
than on the host. In a separate matched guest diagnostic, [batching ext
directory reads](ext2.md) reduced a name scan including path assembly from
692 to 108 ms. GIO also needs per-file metadata and permission checks.
