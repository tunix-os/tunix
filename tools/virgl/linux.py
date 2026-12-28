#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors
"""Launch the disposable Linux guest on the same host placement as benchmark-virgl."""

import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import time

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from qemu_affinity import Qmp, cpu_list, host_topology, pin_helpers, pin_vcpus, validate_pins, verify_affinity
from qemu_platform import native_wait_args, native_wait_profile
from wayland_latency import renderer_environment, renderer_helpers


def run(log, command):
    pins = cpu_list(os.getenv('SERVICE_BENCH_VCPU_CPUS', '1,2'))
    helpers = renderer_helpers(pins, cpu_list(os.getenv('SERVICE_BENCH_HELPER_CPUS', '0,3')))
    validate_pins(pins, helpers, host_topology())
    log.unlink(missing_ok=True)
    with tempfile.TemporaryDirectory() as tmp:
        qmp = Path(tmp) / 'monitor'
        args = [*renderer_environment(), 'taskset', '-c', ','.join(map(str, helpers)),
                *command, *native_wait_args("host,migratable=off", native_wait_profile()),
                '-smp', str(len(pins)), '-qmp', f'unix:{qmp},server=on,wait=off',
                '-vnc', f'unix:{tmp}/screen', '-S']
        log.with_suffix('.command.json').write_text(json.dumps(args, indent=2))
        process = subprocess.Popen(args)
        try:
            monitor = Qmp(qmp, process)
            record = pin_vcpus(monitor, process, pins, helpers, place_render_helpers=True)
            monitor.command('cont')
            monitor.close()
            for event, stage in (('VIRGL_READY', 'measurement_start'),
                                 ('VIRGL_TEXTURE_PASS', 'measurement_end')):
                until = time.monotonic() + 120
                while True:
                    data = log.read_bytes() if log.is_file() else b''
                    if event.encode() in data:
                        break
                    if process.poll() is not None or time.monotonic() > until:
                        raise RuntimeError(f'Linux VirGL guest did not reach {event}. See {log}')
                    time.sleep(.05)
                if stage == 'measurement_start':
                    if b'mesa timing ' in data:
                        raise RuntimeError('measurement started before placement check')
                    record['boot_helpers'] = pin_helpers(process, record)
                record[stage] = verify_affinity(process, record)
            if process.wait(timeout=20):
                raise RuntimeError('Linux VirGL guest did not shut down')
            log.with_suffix('.affinity.json').write_text(json.dumps(record, indent=2))
        finally:
            if process.poll() is None:
                process.kill()
                process.wait()


if __name__ == '__main__':
    run(Path(sys.argv[1]), sys.argv[2:])
