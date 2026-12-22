#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Run the D10 workload against private Linux session buses. No host service activation."""
import argparse
import json
import os
from pathlib import Path
import resource
import shlex
import signal
import socket
import subprocess
import tempfile
import time
from xml.sax.saxutils import escape

from dbus_fixture import SWEEP, WORKLOAD, parse_benchmark, validate_run


def run(args, directory, application, use_broker):
    label = 'linux-broker' if use_broker else 'linux-daemon'
    # A fresh, private socket directory also keeps the launcher's sd-bus
    # connection away from the development host's login session.
    address = 'unix:path=' + str(directory / 'bus')
    env = {k: v for k, v in os.environ.items() if not k.startswith(('DBUS_', 'LISTEN_'))}
    env.update(XDG_RUNTIME_DIR=str(directory), DBUS_SESSION_BUS_ADDRESS=address,
               DBUS_SYSTEM_BUS_ADDRESS=address, XDG_DATA_DIRS=str(directory))
    config = directory / 'session.conf'
    config.write_text(f'''<busconfig>
      <type>session</type>
      <listen>{escape(address)}</listen>
      <auth>EXTERNAL</auth>
      <policy context="default">
        <allow user="*"/><allow own="*"/>
        <allow send_destination="*"/><allow receive_sender="*"/>
      </policy>
      <limit name="max_completed_connections">100000</limit>
      <limit name="max_connections_per_user">100000</limit>
    </busconfig>
''')
    affinity = set(map(int, args.cpus.split(',')))
    listener = None
    if use_broker:
        listener = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        listener.bind(str(directory / 'bus'))
        listener.listen()
        command = [args.launcher, '--scope', 'user', '--config-file', str(config)]
    else:
        command = [args.daemon, '--nofork', '--config-file=' + str(config)]

    pid = os.fork()
    if not pid:
        try:
            os.setsid()
            # Linux broker can also hold a PID fd per connection. The shell's
            # default soft limit can be lower than the requested client count.
            _, hard = resource.getrlimit(resource.RLIMIT_NOFILE)
            resource.setrlimit(resource.RLIMIT_NOFILE, (hard, hard))
            os.sched_setaffinity(0, affinity)
            if listener:
                # sd_listen_fds requires the first socket at 3, not just any
                # inherited fd. Python sockets are close-on-exec by default.
                os.dup2(listener.fileno(), 3)
                os.set_inheritable(3, True)
                env.update(LISTEN_FDS='1', LISTEN_PID=str(os.getpid()))
            os.execvpe(command[0], command, env)
        except Exception:
            import traceback
            traceback.print_exc()
            os._exit(127)
    if listener:
        listener.close()
    try:
        timeout = time.monotonic() + 5
        broker_pid = pid
        while time.monotonic() < timeout:
            if os.waitid(os.P_PID, pid, os.WEXITED | os.WNOWAIT | os.WNOHANG):
                raise RuntimeError(f'{command[0]} exited during startup')
            if use_broker:
                children = Path(f'/proc/{pid}/task/{pid}/children').read_text().split()
                if children and Path(f'/proc/{children[0]}/comm').read_text().strip() == 'dbus-broker':
                    broker_pid = int(children[0])
                    break
            elif (directory / 'bus').is_socket():
                break
            time.sleep(.01)
        else:
            raise RuntimeError('session bus startup timed out')
        env['TEST_BROKER_PID'] = str(broker_pid)
        if args.sweep:
            env['DBUS_BENCH_SWEEP'] = '1'
        if os.sched_getaffinity(broker_pid) != affinity:
            raise RuntimeError(f'{label}: broker affinity changed')
        test = subprocess.Popen(['taskset', '-c', args.cpus, application, label],
                                env=env, stdout=subprocess.PIPE, text=True, start_new_session=True)
        try:
            output, _ = test.communicate(timeout=120)
            print(output, end='')
            if test.returncode or 'dbus-bench passed' not in output:
                raise RuntimeError(f'{label} workload failed')
        finally:
            if test.poll() is None:
                os.killpg(test.pid, signal.SIGKILL)
                test.wait()
        if os.sched_getaffinity(broker_pid) != affinity:
            raise RuntimeError(f'{label}: broker affinity changed')
        samples = parse_benchmark(output)
        validate_run(samples, label, SWEEP if args.sweep else WORKLOAD)
        (args.output / f'{label}.json').write_text(json.dumps(samples, indent=2) + '\n')
        placement = dict(broker_pid=broker_pid, cpus=sorted(affinity), command=command)
        (args.output / f'{label}.affinity.json').write_text(json.dumps(placement, indent=2) + '\n')
    finally:
        try:
            os.killpg(pid, signal.SIGTERM)
        except ProcessLookupError:
            pass
        os.waitpid(pid, 0)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--sweep', action='store_true')
    parser.add_argument('--cpus', required=True)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--daemon', default='dbus-daemon')
    parser.add_argument('--launcher', default='dbus-broker-launch')
    parser.add_argument('--only', choices=('daemon', 'broker'))
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=True)
    app = args.output.resolve() / 'dbus-bench'
    libs = subprocess.check_output(['pkg-config', '--cflags', '--libs', 'dbus-1'], text=True)
    subprocess.run(['cc', '-O2', '-Wall', '-Wextra', '-Werror', 'tests/ports/dbus/client/bench.c',
                    *shlex.split(libs), '-o', app], check=True)
    for broker in (False, True):
        if args.only == ('daemon' if broker else 'broker'):
            continue
        # AF_UNIX path names must fit even when BUILD_DIR is a long path.
        with tempfile.TemporaryDirectory(dir=args.output, prefix='b-') as private:
            run(args, Path(private).resolve(), app, broker)


if __name__ == '__main__':
    main()
