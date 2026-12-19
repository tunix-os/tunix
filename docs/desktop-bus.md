# D-Bus and desktop services {#desktop_bus}

Use D-Bus for discovery, activation and desktop coordination. The system and
login buses run [upstream D-Bus 1.16.6](https://dbus.freedesktop.org/releases/dbus/).
A bus name routes messages. Kernel-checked capabilities and the owning native
service decide whether the caller may operate on a device, account or seat.

## Try it

Inspect names on the system bus and query the device bridge on a disk
installation with `dbus` and `udisks2` installed.

```sh
dbus-send --system --print-reply --dest=org.freedesktop.DBus / org.freedesktop.DBus.ListNames
gdbus call --system --dest org.freedesktop.UDisks2 \
    --object-path /org/freedesktop/UDisks2/Manager \
    --method org.freedesktop.UDisks2.Manager.GetBlockDevices '{}'
```

Run these in a [TVVT session](tvvt-shell.md) or prefix a command with
`dbus-run-session --` for a fresh private bus.

```sh
gdbus call --session --dest org.freedesktop.DBus \
    --object-path /org/freedesktop/DBus --method org.freedesktop.DBus.GetId
dbus-monitor --session
```

A fresh private bus starts empty. To see the panel and applications, use the
bus address inherited from the running graphical login.

| Package | Installs |
| --- | --- |
| `dbus`, `dbus-system-bus-common` | [runit](daemons.md) job, socket setup and system policy |
| `dbus-daemon`, `dbus-session-bus-common` | Broker, private session launcher and session configuration |
| `dbus-user-session` | Login-scoped supervisor scripts sourced by `startwayland` |
| `dbus-bin`, `libdbus-1-3`, `libdbus-1-dev` | CLI clients, shared library and build interfaces |
| `udisks2` | Tunix device bridge, system policy and supervised job |
| `libudev1`, `libudev-dev` | Direct discovery library and development files |
| `gvfs`, `gvfs-backends`, `gvfs-tunix-volume-monitor` | [File services](gvfs.md), read-only archives and native volume discovery |
| `dconf-service`, `dconf-gsettings-backend` | Per-user GSettings changes and notifications |

To build the device bridge from source, install the host GLib development
tools including `gdbus-codegen`. The generator reads the XML interface on
the host. The target daemon links against the Tunix build of GIO.

The system bus runs as `messagebus` (102). The device bridge runs as
`udisks` (103). Both have matching primary groups and drop supplementary
groups. On existing systems, check the [account reservations](multi-user.md#uid-and-gid-allocation)
before enabling these jobs. A same-named login with different IDs will fail
the startup check.

For an existing account store, create only the **missing** system accounts
with `useradd -r messagebus` and `useradd -r udisks`. The account service
selects their reserved IDs and matching groups. Resolve conflicts with
existing identities before enabling the daemons. Leave the accounts locked.
Inspect the running jobs with `sv status dbus udisks2` and the broker log
in `/var/log/dbus/current`.

## Bus lifetimes

| | System | Graphical login |
| --- | --- | --- |
| Address | `unix:path=/run/dbus/system_bus_socket` | `unix:path=$XDG_RUNTIME_DIR/bus` in a private directory for this login |
| Supervisor | `runsvdir` through `/etc/service/dbus` | A separate `runsv` child of `startwayland` |
| Startup | Create the runtime directory and persistent machine ID, bind, drop privileges | Set `DBUS_SESSION_BUS_ADDRESS` and wait for a successful `GetId` before starting the desktop |
| Policy | Default limits on name ownership and methods, with per-package XML in `system.d` | Ordinary same-user desktop communication and upstream session service activation |
| Recovery | Rebind the system path. The device bridge re-enumerates and republishes its objects. | Rebind the session path. Once a new connection succeeds, TVVT restarts the panel to reclaim names. |
| End | Machine shutdown stops the supervisors | Session cleanup stops this login's supervisor and removes its socket and runtime files. |

On a broker restart, reconnect and obtain fresh unique names, matches and
object snapshots. An address may be reused. A previous owner, pending request
or unacknowledged mutation cannot be assumed to survive.

### Application activation

Install a file such as `/usr/share/dbus-1/services/org.example.Player.service`.
A call to the declared name can start the program in the login's environment.

```ini
[D-BUS Service]
Name=org.example.Player
Exec=/usr/bin/example-player
```

The child must connect to the bus and request that name. It can open the public
Wayland socket. The broker marks inherited descriptors close-on-exec in a
single sparse [range operation](vfs.md#descriptor-tables). The session
supervisor also clears `WAYLAND_SOCKET` and login-scoped descriptor numbers
before starting it. System daemons needing privilege use
dedicated supervised jobs and reviewed policy. The system configuration
omits general activation and the setuid launch helper.

## What a port sees

| API | Integration |
| --- | --- |
| libdbus | Upstream framing, validation, matching, name ownership, EXTERNAL authentication and optional Unix FD passing |
| GIO / GDBus | GLib reads credentials from the local socket and uses its ordinary Unix transport. |
| [QtDBus](qt6.md) | Qt 6 uses the packaged libdbus. Applications can use the usual asynchronous proxies and service watchers. |
| [Quickshell](tvvt-shell.md) | A single notification server, StatusNotifier tray and MPRIS model serve all outputs. |

The [wire protocol](https://dbus.freedesktop.org/doc/dbus-specification.html)
and `unix:path` addresses are conventional. The listening transport offers
[direct Unix streams](unix-direct.md). Applications need no additional
handshake or Tunix code. The broker still validates a private copy and makes
a separate delivery for each recipient. An FD goes through the kernel on
each hop, with its rights intact or narrowed. Applications that need to move
bulk data can pass an authorized FD, then use the underlying object directly.

Set `DBUS_TUNIX_MEDIATED=1` **when launching the broker** to compare the
ordinary kernel queues. Setting it only on an application does not change a
running listener. The [qualification guide](dbus-validation.md) describes
the measurements and their limits.

## Device discovery

Use [native device records](device-management.md) for new Tunix drivers and
services. Two compatibility layers project the same lifetimes for ports.

| Interface | What a client may rely on |
| --- | --- |
| `libudev` | Enumerate and filter devices, follow parents, read properties and poll a monitor FD without D-Bus or a Linux compatibility mount. |
| `org.freedesktop.UDisks2` | Enumerate objects at `/org/freedesktop/UDisks2` using `org.freedesktop.DBus.ObjectManager`. Track added and removed interfaces and properties. |
| `org.tunix.Device1` | Read boot-local identity, parent, kind, state, driver, vendor and product for native records including PCI, USB and input. |

### libudev subset

Link with `pkg-config --cflags --libs libudev`. The
@ref libudev.h "public header" lists the available calls.
Treat syspaths as opaque lookup keys. Each device number identifies one
observed lifetime. Neither value grants raw access. This library implements a source
compatibility subset of [libudev](https://www.freedesktop.org/software/systemd/man/latest/libudev.html).
There is no dependency on systemd, netlink or a writable sysfs.

1. Open a monitor before enumerating to cover insertions during the scan.
2. Apply subsystem and device-type filters. Poll its FD and drain events until
   `EAGAIN`. Filtering can consume all pending events.
3. On `ENOBUFS`, rebuild the inventory. The monitor has already advanced to a
   new snapshot boundary. Reconcile by identity and ignore duplicates.
4. Release references when done. A removed observation can still describe
   the old device. Its identity cannot open a replugged replacement.

### Storage objects and permissions

The bridge exports a subset of the
[UDisks2 filesystem API](https://storaged.org/doc/udisks2-api/latest/gdbus-org.freedesktop.UDisks2.Filesystem.html).
See `userspace/compat/udisks/interfaces.xml` for the complete set of methods,
properties and signals.

| Interface | Supported operations |
| --- | --- |
| Manager | Read supported filesystems and list block object paths with `GetBlockDevices`. |
| Drive, Block, Partition | Inspect geometry, transport, names, IDs, readiness, writability and parent links. |
| Filesystem | Observe `MountPoints` and request interactive `Mount` (read-only by default, or explicit `ro` / `rw`) and `Unmount`. |
| `org.tunix.Media1` | Register a desktop agent, receive a confirmation or cancellation and complete a pending request. |

The bridge watches both the device catalog and its mount namespace. A
command-line mount can change `MountPoints` without a hardware event. The
native GIO client supplies `tunix.revision` on media requests and
`tunix.attachment` on unmount. These optional guards reject stale selections.

A request goes to the registering connection or an unambiguous agent for
the sender's bus-authenticated UID. With several sessions for the same UID,
use the intended desktop's own dashboard. Pending approval ends on caller
loss, agent loss, removal or timeout. A reply that claims success is checked
against a fresh mount snapshot. If a reply is lost, inspect current state
before requesting another change.

The [native authorization path](storage-capabilities.md#interactive-removable-media)
requires the active local compositor. Neither the bridge nor a registered
agent gains a raw disk handle. Unsupported options, noninteractive mounts,
formatting, partition edits and device power-off are outside the bridge.
Unmount each filesystem successfully before unplugging the drive.
