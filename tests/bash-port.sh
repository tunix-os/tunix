#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

set -Ee -o pipefail
trap 'printf "Bash fixture failed at line %s\n" "$LINENO" >&2' ERR

TMPDIR=/tmp/bash-test-$$
(umask 077; mkdir "$TMPDIR")
export TMPDIR
trap 'rm -rf -- "$TMPDIR"' EXIT
# Both substitutions run across exec, with enough bytes to fill the pipe.
printf -v block '%040000d' 7
[[ $(/bin/cat <(printf %s "$block")) == "$block" ]]
# With both substitutions on the external command the parent shell's $!
# can be the producer. Capture the writer in this shell and wait for it to
# see EOF before checking its output, even if the pipe holds the whole block.
exec {sink}> >(/bin/cat >"$TMPDIR/out")
writer=$!
/bin/cat <(printf %s "$block") >&"$sink"
exec {sink}>&-
wait "$writer"
[[ $(<"$TMPDIR/out") == "$block" ]]
rm "$TMPDIR/out"
if [[ -x /tmp/gnu-make ]]; then
    (cd "$TMPDIR"; /tmp/gnu-make -f /tmp/jobserver.mk -j3 --jobserver-style=fifo all)
    [[ -f $TMPDIR/left-b && -f $TMPDIR/right-b ]]
    rm "$TMPDIR"/{left,right}-{a,b}
fi
declare -A values=([one]=1 [two]=2)
mapfile -t lines <<< $'north\nsouth'
[[ ${values[two]} == 2 && ${lines[1]} == south && abc123 =~ ^[a-z]+[0-9]+$ ]]
complete -W 'red green' paint
[[ $(compgen -W 'red green' gr) == green ]]
shopt -s extglob
[[ hello == @(hello|world) ]]
[[ $EPOCHSECONDS -gt 0 && $EPOCHREALTIME == *.* ]]
[[ $(printf '%(%Y)T' -1) -ge 2020 ]]
# An expanded configure-style here-document must survive the pipe cutoff.
printf -v contents '%012000d' 17
IFS= read -r actual <<END
$contents
END
[[ $actual == "$contents" ]]
shopt -s nullglob dotglob
leftovers=("$TMPDIR"/*)
[[ ${#leftovers[@]} == 0 ]]
coproc REPLY_JOB { IFS= read -r word; echo "got $word"; read -r done; }
pid=$REPLY_JOB_PID
echo hello >&"${REPLY_JOB[1]}"
read -r answer <&"${REPLY_JOB[0]}"
echo done >&"${REPLY_JOB[1]}"
wait "$pid"
[[ $answer == 'got hello' ]]
enable -f /usr/lib/bash/basename basename
[[ $(type -t basename) == builtin && $(basename /usr/bin/bash) == bash ]]
enable -d basename
[[ $(type -t basename || :) != builtin ]]
history -s 'remember this'
history -w "$TMPDIR/history"
history -c
history -r "$TMPDIR/history"
[[ $(history 1) == *'remember this'* ]]
echo 'Bash script, temporary files, history and loadable builtin passed'
