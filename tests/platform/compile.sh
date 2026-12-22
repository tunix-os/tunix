#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

# Run from a real login in TVVT. Keep the load in its own fair application
# group. Each successful round compiled and linked a new native executable.
set -eu
jobs=$1
work=$(mktemp -d "$HOME/.platform.XXXXXXXX")
cd "$work"
worker=
cleanup() {
    if [ -n "$worker" ]; then
        touch stop
        wait "$worker" || cat build.log
    fi
    cd "$HOME"
    rm -rf -- "$work"
}
trap cleanup EXIT
cat > Makefile <<'END'
copies = $(shell seq $(JOBS))
all: $(addsuffix .elf,$(copies))
%.elf: /usr/share/platform/app.c
	gcc -O2 -fPIC -pie -DTRIAL=$* $< -o $@
END
workload run /bin/sh -ec '
    round=0
    while [ ! -f stop ]; do
        make -s -B -j"$1" JOBS="$1"
        test -x "$1.elf"
        round=$((round + 1))
        echo "$round" > next
        mv next rounds
    done
' builder "$jobs" > build.log 2>&1 &
worker=$!
until [ -s rounds ]; do
    if ! kill -0 "$worker" 2>/dev/null; then
        cat build.log
        exit 1
    fi
    sleep 0.05
done
read -r before < rounds
PLATFORM_TVVT=1 platform-probe 4 direct
kill -0 "$worker"
touch stop
wait "$worker" || { cat build.log; exit 1; }
worker=
read -r after < rounds
test "$after" -gt "$before"
printf 'platform compiled jobs=%s rounds=%s\n' "$jobs" "$after"
