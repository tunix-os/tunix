# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

set -eu
PATH=/bin
export PATH
fail() { echo "busybox-suite: FAILED $*" >&2; exit 1; }
work=/var/busybox-suite
mkdir "$work"
cd "$work"
[ "$(pwd)" = "$work" ] || fail pwd
printf 'alpha\nbeta\nbeta\n' > input
[ "$(cat input | grep '^beta$' | sed 's/beta/gamma/' | wc -l)" = 2 ] || fail pipeline
[ "$(head -n 1 input)" = alpha ] || fail head
[ "$(tail -n 1 input)" = beta ] || fail tail
cp input copied
mv copied moved
ln moved hard
ln -s moved soft
[ -L soft ] && [ "$(cat soft)" = "$(cat input)" ] || fail links
chmod 640 moved
chown 0:0 moved
printf 'tail\n' >> moved
[ "$(tail -n 1 hard)" = tail ] || fail hardlink
sed -i 's/tail/end/' moved
[ "$(tail -n 1 moved)" = end ] || fail sed_inplace
mkdir -p sub/deep
cp -R sub duplicate
[ -d duplicate/deep ] || fail recursive_copy
rm -R duplicate
rmdir sub/deep sub
for name in a b c; do touch "$name.txt"; done
set -- *.txt
[ "$#" = 3 ] && [ "$1" = a.txt ] || fail glob
case abc42 in a*[[:digit:]][[:digit:]]) ;; *) fail pattern_class ;; esac
[ "$(printf '%s' "a b")" = 'a b' ] || fail quoting
n=0
for i in 1 2 3; do n=$((n+i)); done
[ "$n" = 6 ] || fail arithmetic
[ "$(env TESTVAR=value sh -c 'echo "$TESTVAR"')" = value ] || fail environment
[ "$(ls -1 *.txt | wc -l)" = 3 ] || fail ls
if false; then fail false_status; fi
true
if sh -c 'exit 7'; then fail exit_status; else [ "$?" = 7 ] || fail wait_status; fi
if sh -c '('; then fail syntax_status; fi
sh -c 'exit 0' &
pid=$!
wait "$pid"
trap 'printf caught > signal' USR1
kill -USR1 $$
[ "$(cat signal)" = caught ] || fail trap
trap - USR1
cat <<'END' > heredoc
literal $HOME
END
[ "$(cat heredoc)" = 'literal $HOME' ] || fail heredoc
printf 'printf script-ok\n' > plain-script
chmod 755 plain-script
[ "$(./plain-script)" = script-ok ] || fail script_fallback
[ "$(env ./plain-script)" = script-ok ] || fail execvp_fallback
printf 'quoted %s\n' 'hello world' > expected
[ "$(cat expected)" = 'quoted hello world' ] || fail printf
rm a.txt b.txt c.txt
if cat missing; then fail missing_file; fi
if times; then fail unsupported_times; fi
if ulimit; then fail unsupported_ulimit; fi
[ "$(ulimit -s)" = 8192 ] || fail stack_default
[ "$(ulimit -Hs)" = unlimited ] || fail stack_hard_default
(ulimit -Ss 16384 && [ "$(ulimit -s)" = 16384 ]) || fail stack_soft_update
[ "$(ulimit -s)" = 8192 ] || fail stack_subshell_isolation
if ulimit -s 18014398509481984; then fail stack_numeric_overflow; fi
echo 'busybox-suite: native ash commands, files, pipes, scripts, waits and signals passed'
