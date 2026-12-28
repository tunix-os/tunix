#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors
set -eu
cd /usr/cts
export GALLIUM_DRIVER=virpipe EGL_PLATFORM=surfaceless
/usr/bin/mesa-smoke
report=/tmp/cts-$$.log
trap 'rm -f "$report"' EXIT

# The main lists are ordered by feature. Preserve each reason, but keep
# thousands of identical sparse-resource messages off the serial console.
unsupported_groups() {
    sed -n '/^Test case /{s/^.*KHR-[^.]*\.\([^.]*\)\..*/\1/;h;}
            / NotSupported (/{s/^.* NotSupported //;x;p;x;p;}' "$report" |
    {
        previous=
        count=0
        while read -r feature && read -r reason; do
            if [ "$previous" != "$feature $reason" ]; then
                if [ "$count" != 0 ]; then echo "  Not supported: $previous ($count)"; fi
                previous="$feature $reason"
                count=0
            fi
            count=$((count + 1))
        done
        if [ "$count" != 0 ]; then echo "  Not supported: $previous ($count)"; fi
    }
}

ran=0
bad=0
while read -r group || [ -n "$group" ]; do
    selection="--deqp-case=$group"
    total='[0-9]+'
    details=' NotSupported (\|Warning ('
    cases=
    case "$group" in
        ''|'#'*) continue ;;
        # "main" belongs to the pinned CTS checkout. Older revisions of
        # these lists omit entire suites, including packed pixel transfers.
        @gl46-main)
            cases=gl_cts/data/mustpass/gl/khronos_mustpass/main/gl46-main.txt
            ;;
        @gles2-main|@gles3-main|@gles31-main|@gles32-main)
            profile=${group#@}
            cases=gl_cts/data/mustpass/gles/khronos_mustpass/main/${profile%-main}-khr-main.txt
            ;;
        @gles32-ext)
            cases=gl_cts/data/mustpass/gles/khronos_mustpass/main/gles32-khr-glesext.txt
            ;;
        KHR-*) exe=glcts ;;
        dEQP-GLES3.*) exe=deqp-gles3 ;;
        dEQP-GLES31.*) exe=deqp-gles31 ;;
        *) echo "Unknown CTS suite $group"; exit 1 ;;
    esac
    if [ -n "$cases" ]; then
        exe=glcts
        selection="--deqp-caselist-file=$cases"
        total=$(grep -c '^KHR-' "$cases")
        details='Warning ('
    fi
    echo "RUN $group"
    # Ask for an explicit format so dEQP also uses it for reference pixels.
    "./$exe" "$selection" --deqp-surface-width=256 --deqp-surface-height=256 \
        --deqp-gl-config-name=rgba8888d24s8ms0 --deqp-surface-type=pbuffer \
        --deqp-log-images=disable --deqp-log-filename=/dev/null --deqp-log-flush=disable \
        >"$report" 2>&1 </dev/null || bad=1
    sed -n "/^Test case /h;/ Fail (\|Error (\|Crash (\|Timeout (\|$details/{x;p;x;p;};/operation [0-9][0-9]*:/p" "$report"
    if [ -n "$cases" ]; then unsupported_groups; fi
    tail -n 10 "$report"
    if grep -q 'Test run was ABORTED' "$report"; then bad=1; fi
    grep -Eq "^  Passed: +[1-9][0-9]*/$total " "$report" &&
        grep -Eq '^  Failed: +0/' "$report" && grep -Eq '^  Waived: +0/' "$report" || bad=1
    ran=1
done < groups.txt
[ "$ran" = 1 ] && [ "$bad" = 0 ] || exit 1
echo 'VirGL CTS groups passed'
