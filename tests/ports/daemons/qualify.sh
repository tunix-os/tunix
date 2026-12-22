#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

set -eu

# Allow the service's PID file and scheduler startup record to arrive.
cron_ready() {
    for i in 1 2 3 4 5 6 7 8 9 10; do
        if [ -s /run/crond.pid ]; then
            pid=$(cat /run/crond.pid)
            starts=$(grep -cF ' STARTUP ' /var/log/crond/current || :)
            if [ "${starts:-0}" -gt "${1:-0}" ]; then
                return 0
            fi
        fi
        daemon-probe delay
    done
    cat /var/log/crond/current >&2
    return 1
}

await_job() {
    local elapsed=0
    while [ "$elapsed" -lt 30 ]; do
        if grep -Fx "$2" "$1" 2>/dev/null; then
            return 0
        fi
        daemon-probe delay
        elapsed=$((elapsed + 1))
    done
    cat /var/log/crond/current >&2
    return 1
}

# Verify the packaged SNTP service before making deliberate UTC changes.
sv status sntp
ps -A -o pid= -o ppid= -o comm=
sv stop sntp

# PID 1 started runsvdir. A daemon crash must leave the supervisor and logger
# alive, with a new daemon instance admitted by the same lock and service directory.
cron_ready
daemon-probe zoneinfo
await_job /root/cron-startup startup
sv status crond
kill -9 "$pid"
cron_ready "$starts"
sv stop crond

useradd -m cron-test
groupadd cron-team
userctl member cron-team cron-test add
printf '%s\n' 'CRON_TZ=America/New_York' '8 2 * * * true' >/tmp/invalid-cron
if crontab -T /tmp/invalid-cron >/tmp/cron-syntax 2>&1; then
    echo 'crontab accepted a non-UTC scheduling timezone' >&2
    exit 1
fi
grep -F 'CRON_TZ must be UTC or UTC0' /tmp/cron-syntax
daemon-probe 2208996042 # 2040-01-01 02:00:42 UTC
cat >/etc/crontab <<'TAB'
1 2 * * * root echo forward >>/root/cron-calendar
TAB
cat >/etc/cron.d/calendar <<'TAB'
8 2 * * * root echo repeat >>/root/cron-calendar
9 2 * * * root echo after >>/root/cron-calendar
TAB
chmod 600 /etc/crontab /etc/cron.d/calendar
printf '%s\n' '8 2 * * * /usr/bin/daemon-probe identity >"$HOME/cron-identity"' >/tmp/cron-tab
crontab -u cron-test /tmp/cron-tab
crontab -u cron-test -l | grep -F daemon-probe
sv start crond
cron_ready "$starts"

# Skip 02:01 through 02:07, then cross 02:08 a second time after a rewind.
# The fixed 02:01 job must be caught up and the 02:08 jobs must run just once.
daemon-probe 2208996498 # 02:08:18
kill -HUP "$pid"
await_job /root/cron-calendar forward
await_job /root/cron-calendar repeat
await_job /home/cron-test/cron-identity cron-user-ok
daemon-probe 2208996476 # 02:07:56
kill -HUP "$pid"
for i in 1 2 3 4 5 6; do daemon-probe delay; done
daemon-probe 2208996550 # 02:09:10
kill -HUP "$pid"
await_job /root/cron-calendar after
test "$(cat /root/cron-calendar)" = "$(printf 'forward\nrepeat\nafter')"
test "$(cat /root/cron-startup)" = startup
sv status crond
echo 'runit restart, Cronie credentials and clock steps passed'
