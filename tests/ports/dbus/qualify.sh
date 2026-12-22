#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

set -e
export PATH=/usr/bin:/bin:/usr/sbin:/sbin
trap 'test "$?" = 0 || { sv status dbus; cat /var/log/dbus/current; }' EXIT
sv status dbus
dbus-uuidgen --get
dbus-send --system --print-reply --dest=org.freedesktop.DBus / org.freedesktop.DBus.ListNames
dbus-run-session -- dbus-send --session --print-reply --dest=org.freedesktop.DBus / org.freedesktop.DBus.ListNames
useradd -m busclient
# A crash leaves the old pathname behind. A replacement must use a new bus
# identity and keep accepting clients at the original address.
bus_id() {
    dbus-send --system --print-reply=literal --reply-timeout=500 \
        --dest=org.freedesktop.DBus / org.freedesktop.DBus.GetId
}
# Both system daemons are ordinary supervised processes. The device bridge
# must republish its object manager after either one is replaced.
storage_ready() {
    i=150
    until gdbus call --system --dest org.freedesktop.UDisks2 \
        --object-path /org/freedesktop/UDisks2/Manager \
        --method org.freedesktop.UDisks2.Manager.GetBlockDevices '{}' 2>/dev/null | \
        grep /org/freedesktop/UDisks2/block_devices/ >/dev/null; do
        i=$((i-1))
        [ "$i" -gt 0 ] || { sv status udisks2; return 1; }
        sleep 0.05
    done
}
storage_ready
dbus-probe policy
sv -w 5 restart udisks2
storage_ready
initial=$(bus_id)
test -n "$initial"
sv kill dbus
i=80
until current=$(bus_id 2>/dev/null) && [ -n "$current" ] && [ "$initial" != "$current" ]; do
    i=$((i-1))
    [ "$i" -gt 0 ] || exit 1
    sleep 0.05
done
storage_ready
dbus-probe policy
echo 'dbus: system and device bridge crash recovery passed'
cat >/tmp/dbus-deadline.conf <<'EOF'
<busconfig>
  <include>/usr/share/dbus-1/session.conf</include>
  <limit name="pending_fd_timeout">250</limit>
</busconfig>
EOF
dbus-run-session --config-file=/tmp/dbus-deadline.conf -- dbus-probe pending
DBUS_TUNIX_MEDIATED=1 dbus-run-session -- dbus-probe
dbus-probe sparse
export XDG_RUNTIME_DIR=/tmp/desktop-bus
mkdir -m 700 "$XDG_RUNTIME_DIR"
. /usr/libexec/dbus-user-session
# The activated application inherits its public Wayland address, but no
# compositor channel or stale descriptor numbers from the login shell.
export TUNIX_DBUS_CHECK_ENV=1 WAYLAND_DISPLAY=wayland-test WAYLAND_SOCKET=43
export TUNIX_LOGIN_NOTIFY_FD=44 TUNIX_USER_FD=45 TUNIX_STORAGE_FD=46
start_session_bus
unset WAYLAND_SOCKET TUNIX_LOGIN_NOTIFY_FD TUNIX_USER_FD TUNIX_STORAGE_FD
saved_address=$DBUS_SESSION_BUS_ADDRESS
gdbus call --session --dest org.tunix.BusProbe --object-path /org/tunix/BusProbe \
    --method org.tunix.BusProbe.Echo from-gio | grep from-gio
dbus-qt-probe
dbus-probe
sv -w 4 restart "$bus_dir"
test "$saved_address" = "$DBUS_SESSION_BUS_ADDRESS"
dbus-probe
stop_session_bus
rmdir "$XDG_RUNTIME_DIR" || { ls -laR "$XDG_RUNTIME_DIR"; exit 1; }
echo "dbus: guest checks passed"
