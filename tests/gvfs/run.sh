#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

# A disposable shell login, separate from the non-root TVVT media test.
set -eu
export PATH=/usr/bin:/bin:/usr/sbin:/sbin
export HOME=/home/gvtest
mkdir -p "$HOME"
cd "$HOME"
export G_DEBUG=fatal-criticals
export XDG_CURRENT_DESKTOP=TVVT XDG_SESSION_TYPE=wayland
export XDG_RUNTIME_DIR=$(mktemp -d /tmp/gvfs.XXXXXXXX)
. /usr/libexec/dbus-user-session
cleanup() {
    status=$?
    stop_session_bus
    # Do not recursively delete a virtual mount if session cleanup failed.
    if [ ! -d "$XDG_RUNTIME_DIR/gvfs" ]; then rm -rf -- "$XDG_RUNTIME_DIR"; fi
    if [ "$status" != 0 ]; then echo "GVfs failure in $step status=$status"; fi
}
trap cleanup EXIT
step=local
unset DBUS_SESSION_BUS_ADDRESS
if [ "${1-}" != bench ]; then
    gvfs-events
    gvfs-probe local
    gvfs-probe topology
    step=modules
    mkdir modules
    cp /usr/lib/gio/modules/*.so modules/
    gio-querymodules modules
    for sidecar in /usr/lib/gio/modules/*.so.gio; do
        library=${sidecar##*/}
        grep -Fx "${library%.gio}: $(cat "$sidecar")" modules/giomodule.cache
    done
fi
step=login
xdg-user-dirs-update
test "$(xdg-user-dir DOWNLOAD)" = "$HOME/Downloads"
test -d "$HOME/Downloads"
start_session_bus
if [ "${1-}" = bench ]; then
    step=benchmark
    gvfs-bench
    echo 'GVfs benchmark passed'
    exit
fi

step=settings
gvfs-probe session
test "$(dconf read /org/gnome/desktop/interface/color-scheme)" = "'prefer-dark'"
step=recent
echo "GVfs recent file check"
gio list --print-display-names recent:/// | grep -F '100%.txt'
step=metadata
echo tunix >sample.txt
cp sample.txt retained.txt
gio set retained.txt metadata::annotation tvvt
gio info -a metadata::annotation retained.txt | grep -F 'metadata::annotation: tvvt'
step=computer
gio list computer:/// | grep -F 'root.link'
step=trash
gio set sample.txt metadata::annotation restore-me
gio trash sample.txt
test ! -e sample.txt
gio list trash:/// | grep -Fx sample.txt
gio info -a metadata::annotation .local/share/Trash/files/sample.txt | grep -F restore-me
gio trash --restore trash:///sample.txt
gio info -a metadata::annotation sample.txt | grep -F restore-me
test "$(cat sample.txt)" = tunix
for i in 1 2 3 4; do
    echo "$i" >"rapid-$i"
    gio set "rapid-$i" metadata::annotation "item-$i"
    gio trash "rapid-$i"
    gio trash --restore "trash:///rapid-$i"
    gio info -a metadata::annotation "rapid-$i" | grep -F "item-$i"
done
step=trash-watched
gvfs-probe trash
step=metadata-tree
mkdir folder
echo data >folder/note
gio set folder/note metadata::annotation nested
gio move folder renamed
gio info -a metadata::annotation renamed/note | grep -F 'metadata::annotation: nested'
gio remove renamed/note
echo replacement >renamed/note
if gio info -a metadata::annotation renamed/note | grep -F 'metadata::annotation: nested'; then
    exit 1
fi
echo 'GVfs computer, trash and restore passed'
base=archive://file%253A%252F%252F%252Fhome%252Fgvtest%252F
for format in tar.gz tar.xz; do
    step=$format
    tar -caf "sample.$format" sample.txt
    uri="${base}sample.$format/"
    gio mount "$uri"
    gio list "$uri" | grep -Fx sample.txt
    test "$(gio cat "${uri}sample.txt")" = tunix
    projected=$(gvfs-probe path "${uri}sample.txt")
    test "$(cat "$projected")" = tunix
    echo "GVfs POSIX archive read passed"
    if gio copy sample.txt "${uri}other" 2>/dev/null; then exit 1; fi
    gio mount -u "$uri"
done
for format in zip 7z; do
    step=$format
    uri="${base}sample.$format/"
    gio mount "$uri"
    test "$(gio cat "${uri}nested/document.txt")" = zipped
    gio cat "${uri}empty" >empty
    test ! -s empty
    gio cat "${uri}bulk" >received
    cmp payload received
    # The same name and content on a new inode cannot satisfy a stale index.
    cp "sample.$format" replacement
    mv replacement "sample.$format"
    if gio cat "${uri}nested/document.txt" >/dev/null 2>&1; then exit 1; fi
    gio mount -u "$uri"
done
step=archive-names
uri="${base}edge.tar/"
gio mount "$uri"
gio list "$uri" | sort >entries
printf 'deep\nlink\nnested\n' >expected
cmp entries expected
step=archive-duplicate
test "$(gio cat "${uri}nested/sample")" = first
step=archive-link
if gio cat "${uri}link" >/dev/null 2>&1; then exit 1; fi
gio mount -u "$uri"
step=archive-invalid
if gio mount "${base}sample.txt/" >/dev/null 2>&1; then exit 1; fi
echo 'GVfs read-only archive browsing passed'

step=relogin
mkdir -p "$HOME/Personal Documents"
xdg-user-dirs-update --set DOCUMENTS "$HOME/Personal Documents"
stop_session_bus
test ! -d "$XDG_RUNTIME_DIR/gvfs"
rm -rf -- "$XDG_RUNTIME_DIR"
export XDG_RUNTIME_DIR=$(mktemp -d /tmp/gvfs.XXXXXXXX)
xdg-user-dirs-update
test "$(xdg-user-dir DOCUMENTS)" = "$HOME/Personal Documents"
start_session_bus
test "$(gsettings get org.gnome.desktop.interface color-scheme)" = "'prefer-dark'"
gio mime text/plain | grep -F gv-test.desktop
gio info -a metadata::annotation retained.txt | grep -F 'metadata::annotation: tvvt'
gio info -a metadata::annotation sample.txt | grep -F restore-me
step=recovery
# Use our own supervised test children for fault injection. Ordinary
# sessions always let the bus start the services on first use.
stop_session_bus
start_session_bus
/usr/libexec/gvfsd &
daemon=$!
gdbus wait --session --timeout 5 org.gtk.vfs.Daemon
/usr/libexec/gvfsd-metadata &
metadata=$!
gdbus wait --session --timeout 5 org.gtk.vfs.Metadata
gio set retained.txt metadata::annotation after-crash
gio list computer:/// | grep -F root.link
# Kill only the projection owned by the explicit fixture daemon. GIO
# must keep working, and the same archive must get a fresh POSIX path.
uri="${base}sample.tar.gz/"
gio mount "$uri"
projected=$(gvfs-probe path "${uri}sample.txt")
test "$(cat "$projected")" = tunix
ps -A -o pid= -o ppid= -o comm= >projection-processes
projection_pid=
while read -r pid parent name; do
    if [ "$parent" = "$daemon" ] && [ "${name##*/}" = gvfsd-fuse ]; then
        projection_pid=$pid
    fi
done <projection-processes
test -n "$projection_pid"
kill -KILL "$projection_pid"
test "$(gio cat "${uri}sample.txt")" = tunix
for n in $(seq 1 100); do
    if [ "$(cat "$projected" 2>/dev/null || :)" = tunix ]; then break; fi
    sleep .05
done
test "$(cat "$projected")" = tunix
gio mount -u "$uri"
echo 'GVfs isolated projection restart passed'
kill -KILL "$metadata" "$daemon"
wait "$metadata" || :
wait "$daemon" || :
gio list computer:/// | grep -F root.link
gio info -a metadata::annotation retained.txt | grep -F after-crash
gio set retained.txt metadata::annotation recovered
gio info -a metadata::annotation retained.txt | grep -F recovered
echo 'GVfs session restart and daemon recovery passed'
echo 'GVfs desktop integration passed'
