#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors
set -eu
trap 'echo "Linux package failure"' EXIT
cd /usr/share/lx-fixture
tpkg init-db
if tpkg add linux-python3.tpkg; then exit 1; fi
tpkg add linux-*.tpkg
tpkg add link-1.tpkg
if tpkg add link-use.tpkg >/tmp/lx-refusal 2>&1; then exit 1; fi
cat /tmp/lx-refusal
grep -q 'liblx-test.so.1.*LX_2' /tmp/lx-refusal
tpkg remove linux-lx-test
tpkg add link-2.tpkg link-use.tpkg
test "$(linux-run -- /usr/bin/lx-link)" = "resolved version 2"
if tpkg remove linux-lx-test; then exit 1; fi
tpkg remove linux-lx-link
tpkg remove linux-lx-test
echo "Linux package versions: required symbol and removal checks passed"
for bad in bad-*.tpkg; do
    echo "Linux package control: $bad"
    if tpkg add "$bad" >/tmp/lx-refusal 2>&1; then exit 1; fi
    cat /tmp/lx-refusal
    case "$bad" in
        bad-abi*) grep -q 'unsupported Linux runtime' /tmp/lx-refusal ;;
        bad-catalog*) grep -q 'overlong Linux catalog' /tmp/lx-refusal ;;
        bad-digest*) grep -q 'image record does not match' /tmp/lx-refusal ;;
        bad-path*|bad-directory*) grep -q 'outside its private runtime' /tmp/lx-refusal ;;
        bad-stale*) grep -q 'unused Linux image' /tmp/lx-refusal ;;
        *) grep -q '/usr/bin/linux-invalid-.*(Linux image)' /tmp/lx-refusal ;;
    esac
done
test "$(tpkg owner /linux/usr/bin/python3.13)" = linux-python3
test "$(linux-run /usr/bin/echo default)" = default
test "$(linux-run --installed -- /usr/bin/echo explicit)" = explicit
test "$(linux-run --runtime /linux /usr/bin/echo custom)" = custom
if linux-run --installed --runtime /linux /usr/bin/echo; then exit 1; else test "$?" = 2; fi
test "$(linux-run --external -- /linux/usr/bin/echo local)" = local
test "$(linux-run --children -- /bin/sh -c 'echo system | cat')" = system
linux-run -- /usr/bin/python3.13 -I -B -m pip --version
linux-run -- /usr/bin/python3.13 -I -B -c 'import markupsafe._speedups, ssl, sqlite3'
if [ -f linux-python3-wheels.tpkg ]; then
    # Providers included in the measurement remain dependencies even
    # when no ELF DT_NEEDED entry points to them.
    if tpkg remove linux-python3-markupsafe; then exit 1; fi
    if [ -f linux-desktop.tpkg ] && tpkg remove linux-desktop; then exit 1; fi
    digest=$(cat candidate)
    refused() {
        "$@" && exit 1 || test "$?" = 126
    }
    # Only this disposable test image grants the measured set directly.
    # Test both sides of each boundary, including the installed .list files.
    set -- --qualified -- /usr/bin/python3.13 -I -S -B -c
    refused lx-as-user --approve "$digest"
    refused lx-as-user "$@" pass
    linux-run --approve "$digest"
    refused linux-run "$@" pass
    lx-as-user "$@" "$(cat workload.py)"
    linux-run --withdraw "$digest"
    refused lx-as-user "$@" pass
    echo "Linux package qualification: installed approval and withdrawal passed"
    tpkg remove linux-python3-wheels
fi
if [ -f linux-desktop.tpkg ]; then
    export XDG_RUNTIME_DIR=/tmp/wayland-lx WAYLAND_DISPLAY=wayland-0
    mkdir -m 700 "$XDG_RUNTIME_DIR" /tmp/lx-capture /tmp/lx-home
    twc --socket "$WAYLAND_DISPLAY" --size 640x480 --capture /tmp/lx-capture/frame.ppm -- \
        linux-run --wayland --read-only /tmp/lx-capture /input -- \
        /usr/bin/lx-window --check /input/frame.ppm
    dbus-run-session -- linux-run --session-bus -- /usr/bin/dbus-send \
        --session --type=method_call --print-reply --dest=org.freedesktop.DBus \
        /org/freedesktop/DBus org.freedesktop.DBus.ListNames >/tmp/lx-bus
    grep -q org.freedesktop.DBus /tmp/lx-bus
    echo 'Linux D-Bus client: native session peer and ListNames passed'
    for client in lx-gtk lx-qt; do
        rm -f /tmp/lx-capture/frame.ppm
        echo "Linux desktop: $client"
        twc --socket "$WAYLAND_DISPLAY" --size 640x480 --capture /tmp/lx-capture/frame.ppm -- \
            linux-run --wayland --read-only /tmp/lx-capture /input \
            --read-write /tmp/lx-home /work -- "/usr/bin/$client" --check
    done
    if [ -f /linux/usr/bin/lx-egl ]; then
        linux-run -- /usr/bin/python3.13 -I -B -c '
import ctypes, errno
lib = ctypes.CDLL(None, use_errno=True)
assert lib.syscall(158, 0x54550005, b"render", 0) == -1
assert ctypes.get_errno() == errno.EPERM
# A worker without --render may not attach, even with a render peer in
# another process. The permission check precedes the request copy.
ctypes.set_errno(0)
assert lib.syscall(158, 0x54550006, None) == -1
assert ctypes.get_errno() == errno.EPERM'
        linux-run --render -- /usr/bin/lx-egl
        twc --local-session --socket "$WAYLAND_DISPLAY" --gpu -- \
            linux-run --wayland --render -- /usr/bin/lx-window-egl
    fi
    tpkg remove linux-desktop
fi
if tpkg remove linux-runtime; then exit 1; fi
# A data projection alone must never turn an extracted wheel into a code
# source. Remove the installed copy, then explicitly name the rebuilt DSO.
mkdir -m 755 /tmp/lx-extra
cp -R /linux/usr/lib/python3/dist-packages/markupsafe /tmp/lx-extra/
tpkg remove linux-python3-markupsafe
set -- /tmp/lx-extra/markupsafe/*.so
test "$#" -eq 1 && test -f "$1"
library=$1
set -- -- /usr/bin/python3.13 -I -S -B -c '
import sys
sys.path.insert(0, "/input")
import markupsafe
try:
    import markupsafe._speedups as mod
except ImportError:
    assert sys.argv[1] == "data"
else:
    assert sys.argv[1] == "code"
    assert mod.__file__.startswith("/input/")
    assert mod._escape_inner("<x>") == "&lt;x&gt;"'
lx-as-user --read-only /tmp/lx-extra /input "$@" data
lx-as-user --read-only /tmp/lx-extra /input \
    --library "/input/markupsafe/${library##*/}" "$library" "$@" code
echo 'Linux Python: local extension needs an explicit code source'
tpkg remove linux-python3-pip
tpkg remove linux-python3
linux-run -- /usr/bin/uname -s
tpkg remove linux-utils
tpkg remove linux-runtime
tpkg remove linux-run
test ! -e /usr/bin/linux-run
test ! -e /linux/usr/bin/python3.13
trap - EXIT
echo 'Linux runtime package integration passed'
