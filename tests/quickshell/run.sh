#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

set -eu
umask 077
HOME=$(mktemp -d /tmp/test-qs.XXXXXXXX)
export HOME
trap 'rm -rf -- "$HOME"' EXIT
if [ "${1-}" = egl ]; then
    set -- --gpu
else
    require_recovery=1
    set --
fi
# Send the ready marker through immediately. The host injects a key to
# obtain a real keyboard serial for the client's clipboard request.
(
    startwayland --desktop "$@" --panel /usr/libexec/tunix/qs-probe &&
        touch "$HOME/exited"
) 2>&1 | tee "$HOME/log"
test -f "$HOME/exited"
log=$(cat "$HOME/log")
if [ "${require_recovery:-}" = 1 ]; then
    case "$log" in *'QS early failure recovered'*) ;; *) exit 1 ;; esac
fi
case "$log" in
    *'QS shell checks passed'*) ;;
    *) exit 1 ;;
esac
if kill -0 "$(cat "$HOME/pid")" 2>/dev/null; then
    echo 'The panel survived logout'
    exit 1
fi
echo quickshell Tunix qualification passed
