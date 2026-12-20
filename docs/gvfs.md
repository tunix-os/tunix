# Files, media and desktop settings {#desktop_files}

Use **Super+E** to open [Files](file-manager.md). The [launcher](launcher.md)
uses the same desktop entries and MIME handlers as the file manager.

Applications use [GIO](https://docs.gtk.org/gio/) for both local paths and
desktop locations. A native file stays on the [VFS](vfs.md) path. A URI
such as `trash:///` selects a per-login GVfs backend. Use the async interfaces
for operations that could read a directory, activate a service or prompt
the user.

## Try it in TVVT

These commands use the current graphical login and its private [session
bus](desktop-bus.md). No administrator account is required.

```sh
xdg-user-dir DOWNLOAD
gio mount -li
gio list -d computer:///
gio list trash:///
gio list recent:///
gio mime text/plain
gsettings get org.gnome.desktop.interface color-scheme
```

To try trash and restore, create a file with an unused name in your home
directory. After `gio trash`, use the name reported by `gio list trash:///`.
A name collision may change it.

```sh
example=$(mktemp "$HOME/restore.XXXXXXXX")
gio set "$example" metadata::annotation "Keep this note"
gio trash "$example"
gio list trash:///
```

Restore with `gio trash --restore trash:///NAME`. Then run
`gio info -a metadata::annotation "$example"` to check the note.

## Locations and ownership

| Location or API | Handler | What it provides |
| --- | --- | --- |
| Local paths and file URIs | GLib local files | Native reads, writes, async operations, file monitoring and filesystem attributes |
| `trash:///` | `gvfsd-trash` | Trash listing, deletion and restore with the original path |
| `recent:///` | `gvfsd-recent` | Bookmarks recorded by applications in the user's XBEL history |
| `computer:///` | `gvfsd-computer` | Filesystem root, devices, volumes and current mount targets |
| `archive://` | `gvfsd-archive` and libarchive | Read-only traversal and streaming of individual regular files |
| `sftp://user@host/path` | `gvfsd-sftp` and OpenSSH | Remote files over an authenticated SSH connection |
| `$XDG_RUNTIME_DIR/gvfs` | `gvfsd-fuse` | POSIX paths for locations exported by the login's GVfs mounts |
| `metadata::*` | `gvfsd-metadata` | Per-user annotations outside the selected filesystem |
| `xattr::*` | Local VFS | Filesystem extended attributes when supported |

The desktop uses [GVfs 1.62](https://download.gnome.org/sources/gvfs/1.62/).
D-Bus activates the manager and metadata writer on demand. The manager
starts backends for requested locations. They run as the login user and
need no raw disk access.

The trash backend monitors its directories with inotify. It checks pending
changes before reusing a listing, including on filesystems where a trash
and restore can share the same directory timestamp. Queue overflow or an
unavailable watch forces a rescan.

For archive browsing, use GIO's archive location and mount it before listing.
The inner file URI is escaped as a mount identifier, then escaped again for
the outer URI. This example assumes `/tmp/sample.zip` already exists.

```sh
location='archive://file%253A%252F%252F%252Ftmp%252Fsample.zip/'
gio mount "$location"
gio list "$location"
gio mount -u "$location"
```

An archive has an index per directory. Duplicate entries keep the first
accepted item. Absolute paths and parent escapes are skipped. Links are
descriptive and cannot be opened as regular files. A new stream checks
the backing file against the mounted version. Remount after replacing the
archive. An open reads the member through libarchive, so seeking far into
a compressed stream may still require decoding earlier data.

## Opening a virtual file from another application

GIO clients should keep using their `GFile`. To pass a filename to a
POSIX-only application, call `g_file_get_path()` on the mounted file.
Check for a null result. Some virtual items have no local representation.
The returned path belongs to the login and can disappear on unmount or
logout. Store the URI for later use.

For example, replace the account and server below with a reachable SSH
account. OpenSSH applies the user's keys, agent and host-key checks.

```sh
gio mount sftp://user@host/
gio list sftp://user@host/
ls "$XDG_RUNTIME_DIR/gvfs"
gio mount -u sftp://user@host/
```

The manager starts `gvfsd-fuse` in the private runtime directory. A crash
withdraws the old [userspace mount](userfs.md). The manager restarts a
previously registered projection. GIO remains available during that gap.
Reopen any POSIX descriptors against the new mount. A deliberate unmount
or a helper that never registered does not trigger a restart loop.

Some backends write to a temporary file and publish its replacement when
the GIO output stream closes. The projection closes that stream during
FLUSH or FSYNC so an immediate reader can see the new contents. Check
the result of `close` or `fsync` to observe remote commit errors.

For a mount outside the desktop, use [SSHFS](userfs.md). This build omits
SMB, WebDAV, network discovery, cameras and mobile-device backends.

## Login state and applications

`startwayland` exports `XDG_CURRENT_DESKTOP=TVVT` and
`XDG_SESSION_TYPE=wayland` before starting the session bus. It runs
`xdg-user-dirs-update` when installed. Use the [XDG base directories](https://specifications.freedesktop.org/basedir/latest/)
instead of embedding the paths below.

| Default location | Purpose |
| --- | --- |
| `~/.config/user-dirs.dirs` | Localized or user-selected folders. Query with `g_get_user_special_dir()`. |
| `~/.config/mimeapps.list` | User [associations](https://specifications.freedesktop.org/mime-apps-spec/latest/associations.html). Set a handler with `gio mime text/plain NAME.desktop`. |
| `~/.local/share/applications`, `/usr/share/applications` | User and packaged desktop entries. Validate with `desktop-file-validate`. |
| `~/.config/dconf/user` | Persistent GSettings values. [dconf](https://download.gnome.org/sources/dconf/51/) serves writes and broadcasts changes. |
| `~/.local/share/gvfs-metadata` | Metadata trees and change journals |
| `$XDG_RUNTIME_DIR` | Private login bus, Wayland socket and transient state |

GIO reads `mimeinfo.cache` when available. For an uncached or newly populated
application directory, it builds an in-memory index on the first MIME
lookup. A directory change invalidates the view. Use
`update-desktop-database ~/.local/share/applications` after editing user
entries in place. Launch via
`GAppInfo` to preserve argument boundaries, including UTF-8 filenames.
`Terminal=true` can use [tvvtt](tvvtt.md) in a separate window.

### Annotation lifetime

| Operation | Behavior |
| --- | --- |
| Directory listing | Query the local tree and journal. A missing store is remembered for this listing only. A new listing can see the first note written in the meantime. |
| Move or remove through GIO | Wait for the metadata writer for an annotated file or subtree. Unrelated names avoid the writer round trip. |
| Rename through POSIX | The operation bypasses GIO's annotation callbacks. |
| Remount a partition | A verified, unique filesystem UUID lets annotations follow the remount. Ambiguous aliases do not select a UUID tree. |

## Native integration

| GLib facility | Tunix implementation |
| --- | --- |
| `GThread`, `GTask` | [Native pthreads](pthread-runtime.md), scheduler placement and the existing hardware wait policy |
| `GMainContext`, `GCancellable` | `ppoll` and [event counters](ipc.md#event-counters) for cross-thread wakeups |
| `GFileMonitor` | [inotify](fsnotify.md) on local directories, backend events on virtual ones |
| `GUnixMountMonitor` | A [namespace watch](mount-filesystems.md#observing-topology-changes) for live attachments and a separate file watch for fstab |
| Subprocesses and DNS | Native spawn support and libc's resolver through `network-srv` |
| GVfs file streams | D-Bus passes a [byte-only socket pair](ipc.md#descriptor-receive-outcomes) endpoint. Subsequent stream frames use that connection. |

### Volume discovery

The [native GIO monitor](https://docs.gtk.org/gio/class.NativeVolumeMonitor.html)
joins two observations in the application. A filtered [device watch](device-management.md)
supplies drives and usable partitions. A namespace snapshot supplies
attachments. Both watches are installed before initial enumeration.
Cached list calls take references without a bus round trip.

| GIO object | Identity | Lifetime |
| --- | --- | --- |
| `GDrive` | Disk device ID | Exists until removal or replacement |
| `GVolume` | Partition ID and layout revision | Identifies a supported ext2, ext4 or FAT32 volume |
| `GMount` | Namespace attachment ID | Retires on detach, even if the same path is reused |

Use the default main context for the monitor. Publish complete snapshots
before notifying observers. On overflow resnapshot, and on temporary failure
retain the previous view for display while disabling actions. Old references
cannot select new media. A path lookup from an async worker checks the
current attachment before returning a live object.

### Mount requests

1. Call `g_volume_mount()` for an eligible USB volume or
   `g_mount_unmount_with_operation()` to release a personal attachment.
2. The monitor sends the observed identity to the [storage bridge](desktop-bus.md#storage-objects-and-permissions)
   on a private system-bus connection. The active user's Quickshell agent
   handles confirmation. Native storage and namespace checks still apply.
3. On success, refresh the caller's view and confirm the result. Closing the
   connection abandons pending approval. If a reply is lost, inspect the
   current state before taking another action.

No automatic mounting, force-unmount or physical eject is requested.
Internal disks remain discoverable without granting control over them.

## Packaging and validation

The default disk includes the runtime packages. The embedded recovery
environment needs none of them. [Port recipes](ports.md) use host tools for
data caches and keep target binaries out of host probes.

| Packages | Contents |
| --- | --- |
| `gvfs`, `gvfs-common`, `gvfs-libs`, `gvfs-daemons` | GIO client, data, common libraries and session services |
| `gvfs-tunix-volume-monitor`, `udisks2` | Native GIO objects and the Tunix system-bus adapter |
| `gvfs-backends`, `libarchive13t64` | Archive support |
| `gvfs-fuse`, `libfuse3-4`, `fuse3` | Per-login projection and the unmount tool |
| `gvfs-sftp`, `openssh` | SFTP through GIO |
| `dconf-gsettings-backend`, `dconf-service`, `dconf-cli`, `gsettings-desktop-schemas` | Settings and tools |
| `xdg-user-dirs`, `desktop-file-utils`, `shared-mime-info`, `adwaita-icon-theme` | User directories, launchers, type detection and icons |

An installed GIO module can ship a sibling `.so.gio` file listing the
extension points returned by `g_io_module_query()`. Keep both in the same
package. This enables lazy loading without a shared writable module index.
The guest checks each declaration against `gio-querymodules`.

| Target | Coverage |
| --- | --- |
| `test-gvfs-linux` | Run the event counter contract on Linux for comparison. |
| `test-gvfs`, `test-gvfs-uefi` | Counter and watch semantics, FAT32 remount, settings, associations, metadata, trash, recent files, archives and daemon recovery. Select `ROOT_FS=ext2` or `ext4`. |
| `test-gvfs-desktop` | Full TVVT login, terminal launch, USB confirmation, stale handles, hot removal and bus restart. Select `TVVT_NATIVE_RENDERER=pixman` or `egl`. |
| `test-userfs-ssh`, `test-userfs-ssh-uefi` | SSHFS, GIO SFTP and projected access to the same authenticated account |
| `benchmark-gvfs` | Cross-thread dispatch, cached volume and settings reads, directory listing and archive scaling. Retains timing and placement reports. |

See the [desktop qualification results](dbus-validation.md#desktop-file-services)
for guest configuration, timings and comparison boundaries.
