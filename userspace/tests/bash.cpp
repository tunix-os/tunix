// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <tunix.h>
#include <stdlib.h>
#include <string.h>

#if TUNIX_SELF_TESTS && TUNIX_BASH
namespace {
void run(const char* script, int expected) {
    const auto child = fork();
    if (!child) {
        char name[] = "/bin/bash", option[] = "-c";
        char path[] = "PATH=/bin", home[] = "HOME=/", zone[] = "TZ=UTC0";
        char* environment[] = {path, home, zone, nullptr};
        char* arguments[] = {name, option, const_cast<char*>(script), nullptr};
        execve(name, arguments, environment);
        _exit(126);
    }
    int status = 0;
    if (child < 0 || waitpid(child, &status, 0) != child || !WIFEXITED(status) ||
        WEXITSTATUS(status) != expected) {
        constexpr char failure[] = "userspace: FAILED native Bash command\n";
        write(2, failure, sizeof(failure) - 1);
        for (const char* end = script; *end; ++end) {
            write(2, end, 1);
        }
        write(2, "\n", 1);
        _exit(106);
    }
}
}

extern "C" void bash_tests() {
    run(R"BASH(set -e
value=hello
[ "$value" = hello ]
[ "$((6 * 7))" = 42 ]
declare -A parameters=([shell]=bash)
[[ ${parameters[shell]} == bash && abc =~ ^[a-z]+$ ]]
answer() { printf '%s' "$1"; }
[ "$(answer native)" = native ]
for n in one two three; do case "$n" in one|two|three) :;; *) exit 8;; esac; done
cd /bin
[ "$PWD" = /bin ]
[ "$(pwd)" = /bin ]
set -- /bin/ba*
[ "$1" = /bin/bash ]
export CHECK_EXPORT=works
[ "$(bash -c 'printf %s "$CHECK_EXPORT"')" = works ]
printf 'bash-test: builtins/expansion/environment passed\n'
)BASH",
        0);
    run(R"BASH(set -e
printf 'pipe-data\n' | (read word; [ "$word" = pipe-data ])
bash -c 'read -r word < "$1"; [[ $word == inherited ]]' bash <(echo inherited)
read word <<'DOCUMENT'
here-data
DOCUMENT
[ "$word" = here-data ]
exec 7>/dev/null
printf 'discarded\n' >&7
exec 7>&-
[ "$(bash -c 'printf child')" = child ]
bash -c 'exit 7' && exit 8
[ "$?" = 7 ]
bash -c 'exec /bin/bash -c "exit 9"' && exit 8
[ "$?" = 9 ]
printf 'bash-test: pipes/heredoc/exec/status passed\n'
)BASH",
        0);
    run(R"BASH(set -e
trap 'seen=yes' USR1
kill -USR1 $$
[ "$seen" = yes ]
[ "$(trap 'printf exited' EXIT; :)" = exited ]
bash -c 'exit 0' &
wait $!
[ "$(printf '%(%F)T' 0)" = 1970-01-01 ]
[ "$EPOCHSECONDS" -gt 0 ]
[[ $EPOCHREALTIME == *.* ]]
[ "$(printf '%(%Y)T' -1)" -ge 2020 ]
[ "$(printf '%(%Y)T' -2)" -ge 2020 ]
if printf x >/cannot-create; then exit 8; fi
read -t 0.02 word && exit 8
[ "$?" = 142 ]
printf 'bash-test: traps/wait/timeouts/limits passed\n'
)BASH",
        0);
    constexpr char prefix[] = "if read word <<'END'\n";
    constexpr char suffix[] = "\nEND\nthen exit 8; fi\n";
    char* large = static_cast<char*>(malloc(sizeof(prefix) + 5000 + sizeof(suffix)));
    if (!large) {
        _exit(107);
    }
    memcpy(large, prefix, sizeof(prefix) - 1);
    memset(large + sizeof(prefix) - 1, 'x', 5000);
    memcpy(large + sizeof(prefix) - 1 + 5000, suffix, sizeof(suffix));
    run(large, 0);
    free(large);
    run("command_that_does_not_exist", 127);
    run("if", 2);
    constexpr char marker[] = "userspace: native Bash command suite passed\n";
    write(1, marker, sizeof(marker) - 1);
}
#endif
