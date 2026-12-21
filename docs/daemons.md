# Ordinary daemons and cron {#ordinary_daemons}

Tunix init runs the boot and mount sequence, launches signed core services and
drivers, starts console login, and reaps orphaned processes. On a disk root with
the runit package installed, init also launches `/usr/bin/runsvdir /etc/service`
in its own session. The supervisor inherits the default network context and
runs ordinary processes under Unix credentials. Core service and driver authority
still comes from Tunix's controlled launch and explicit capability delegation.

The [D-Bus packages](desktop-bus.md#bus-lifetimes) enable two system jobs,
`dbus` and `udisks2`. Each graphical login independently supervises its
session bus. Stopping the system broker interrupts applications on that bus.

## Managing daemons

`make demo` includes runit 2.3.1 and Cronie 1.7.2. The runit package ships
`runsvdir`, `runsv`, `sv`, and `svlogd`. An administrator enables a service
by linking its directory under `/etc/service`. Put the executable `run` script
in a root-owned directory under `/etc/sv`. Use `exec` to start the daemon in
the foreground so runit tracks its actual process. An optional executable
`log/run` can consume stdout. Use `exec 2>&1` in the service script to include
stderr. Protect the service directory, scripts, and control FIFOs under normal
filesystem permissions.

Runit uses monotonic time for supervision, status ages, and log rotation
intervals. Use Tunix's `sv` to interpret the boot-relative timestamps in
`supervise/status`. Log line timestamps and archive names still use UTC.

```sh
sv status crond
sv stop crond
sv start crond
```

`runsv` restarts an enabled daemon if it exits. A `down` file in its service
directory keeps it down on a fresh supervisor launch. Removing the link
withdraws the daemon from supervision. Init logs loss of `runsvdir`; the
administrator can investigate and relaunch it. During machine shutdown, init
asks runsvdir to stop the daemons and gives finish hooks and loggers time to
exit before signaling the remaining user processes. See [shutdown and reboot](power.md).

The runit package enables SNTP through `/etc/service/sntp`. Its run script
executes `/bin/sntp -Ds`. The client reads `/etc/time.conf` at startup and
defaults to `pool.ntp.org`. Use [Date & Time](fast-clock.md#date-and-time-settings)
to apply the server and boot policy together.

| Administrative action | Command |
| --- | --- |
| Inspect the live client | `sv status sntp` |
| Stop until the next supervisor start | `sv stop sntp` |
| Disable across boots | `touch /etc/sv/sntp/down && sv stop sntp` |
| Re-enable | `rm -f /etc/sv/sntp/down && sv start sntp` |

Read `/var/log/sntp/current` for SNTP diagnostics and
`/var/log/crond/current` for Cronie activity and job output. Both log directories
are root-only. See [Wall-clock adjustments and SNTP](fast-clock.md#wall-clock-adjustments-and-sntp)
for SNTP's timing and trust model.

## Scheduled jobs

Cronie runs in the foreground under runit and starts with an empty schedule on a
fresh image. It reads the system table `/etc/crontab` and root-owned fragments in
`/etc/cron.d`. Entries in both use the system format with a username after the
five calendar fields. Use root-owned files with mode `0644` or `0600`.

```cron
15 3 * * * root /usr/local/bin/nightly
```

Root can install an individual user's table with
`crontab -u USER FILE` and inspect it with `crontab -u USER -l`. A user-table
entry omits the username field. The spool `/var/spool/cron` is root-only. Jobs
run with the selected account's UID, GID, and supplementary groups. The package
routes job output to the service log and starts only the main Cronie scheduler.

Cronie schedules in UTC. `CRON_TZ` accepts `UTC` and `UTC0`. The scheduler
checks for crontab file changes when it wakes.

| Clock or lifecycle event | Scheduling behavior |
| --- | --- |
| Forward step of less than three hours | Catch up fixed-time jobs skipped by the step. Wildcard schedules follow their own rules. |
| Backward step of less than three hours | Avoid rerunning fixed-time jobs in the repeated interval. |
| Large clock correction | Reset the scheduler to the new wall clock. |
| Tunix boot or daemon restart | Run `@reboot` jobs once per Tunix boot. Init clears Cronie's marker after mounting the disk root. The marker survives daemon restarts. |

`make -j32 test-daemons` and `make -j32 test-daemons-uefi` exercise the pinned
packages on a disposable disk root. The fixture checks SNTP supervision, runit
restart and control, system and user table execution, credential drop, the
per-boot marker, and forward and backward UTC steps.
