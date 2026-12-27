#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Pinned two-vCPU N7 application/stack/NIC measurements on private Linux TAPs.

Invoke explicitly under unshare -Urn. No scripted queue mapping, host interface,
route, firewall or persistent namespace is changed. The native Linux peer uses
SO_REUSEPORT UDP workers and independent TCP connections on helper CPUs.
"""
from qemu_platform import GUEST_MEMORY_MIB, native_wait_args, native_wait_profile
import argparse
import hashlib
import json
import os
from pathlib import Path
import platform
import re
import select
import socket
import subprocess
import tempfile
import time

from nic_tap import Queues
from qemu_affinity import Qmp, cpu_list, host_topology, validate_pins, pin_vcpus, pin_helpers, verify_affinity
from smoke import LOCAL_QEMU, SGR
import pci_group_fixture

ROOT = Path(__file__).resolve().parent.parent


def records(text, prefix):
    return [dict(field.split('=', 1) for field in line[len(prefix):].split())
            for line in text.splitlines(keepends=True) if line.endswith('\n') and line.startswith(prefix)]


def parse(text, owners, required, family=4):
    if 'network-bench: passed' not in text or 'FAILED' in text or '[panic]' in text:
        raise ValueError('incomplete benchmark or guest failure')
    family_rows = records(text, 'network-bench-family ')
    if family_rows != [dict(value=str(family))] and not (family == 4 and not family_rows):
        raise ValueError('benchmark family does not match requested image')
    configs = records(text, 'network-bench-config ')
    clients = max(2, owners)
    if configs != [dict(owners=str(owners), clients=str(clients), iterations='128', warmup='16', samples='5')]:
        raise ValueError('unexpected benchmark geometry')
    tuning = records(text, 'network-bench-tuning ')
    if (len(tuning) != 1 or set(tuning[0]) != {'spins', 'nic_batch', 'checksum_avx2'} or
            tuning[0]['spins'] not in ('1', '4', '8', '32', '128') or
            any(tuning[0][key] not in ('0', '1') for key in ('nic_batch', 'checksum_avx2'))):
        raise ValueError('missing or invalid tuning identity')
    gates = records(text, 'network-bench-wait ')
    if sorted(row['role'] for row in gates) != ['app', 'nic', 'nic', 'stack']:
        raise ValueError('missing role hardware qualification')
    bit = {'mwaitx': 1, 'waitpkg': 2}[required]
    mode = {'mwaitx': 3, 'waitpkg': 4}[required]
    for gate in gates:
        if (int(gate['mode']) != mode or int(gate['cpus']) != 2 or int(gate['tsc_hz']) <= 0 or
                not int(gate['features']) & bit or not int(gate['usable']) & bit):
            raise ValueError('unqualified common-TSC/CPL3 backend')
    waits = records(text, 'network-bench-waits ')
    expected = [('stack', i) for i in range(max(2, owners))] + [('nic', i) for i in range(owners)] * 2
    if sorted((r['role'], int(r['owner'])) for r in waits) != sorted(expected):
        raise ValueError('missing joined owner wait counters')
    if any(int(r['hardware']) <= 0 or int(r['pauses']) for r in waits):
        raise ValueError('owner did not execute required hardware helper or used PAUSE')
    rows = [{k: int(v) for k, v in r.items()} for r in records(text, 'network-bench ')]
    expected_rows = {(sample, workload, direct, 1024 if geometry else 64, 8 if geometry else 1)
                     for sample in range(5) for workload in range(4) for direct in range(1 if workload == 3 else 2)
                     for geometry in range(1 if workload == 3 else 2)}
    keys = [(r['sample'], r['workload'], r['mode'], r['bytes'], r['depth']) for r in rows]
    if len(keys) != len(set(keys)) or set(keys) != expected_rows:
        raise ValueError('missing/duplicate measured workload')
    for row in rows:
        if (row['operations'] != clients * 128 or row['ns'] <= 0 or
                not 0 < row['p50_ns'] <= row['p99_ns'] or row['pauses'] or
                row['client_cpus'] != 3 or (not row['mode'] and row['direct']) or
                (row['mode'] and (not row['hardware'] or not row['direct']))):
            raise ValueError('invalid sample, missing execution or fallback')
        row['operations_s'] = row['operations'] * 1e9 / row['ns']
        row['payload_bytes_s'] = row['operations_s'] * row['bytes']
    cpu = records(text, 'network-bench-cpu ')
    cpu_keys = [(r['role'], *(int(r[k]) for k in ('sample', 'workload', 'mode', 'bytes', 'depth')))
                for r in cpu]
    expected_cpu = {(role, *key) for role in ('app', 'stack', 'nic0', 'nic1') for key in expected_rows}
    if len(cpu_keys) != len(set(cpu_keys)) or set(cpu_keys) != expected_cpu:
        raise ValueError('incomplete per-process CPU/RSS accounting')
    if any(int(r[k]) < 0 for r in cpu for k in ('user_ns', 'kernel_ns', 'irq_ns', 'rss_before', 'rss_after')):
        raise ValueError('invalid CPU/RSS counter')
    queues = records(text, 'network-bench-queues ')
    if sorted(r['kind'] for r in queues) != [
            'errors', 'fragment_output', 'frames', 'output', 'stream_output', 'tcp', 'udp']:
        raise ValueError('missing or unexpected owner queue occupancy')
    for row in queues:
        peak, publications, pressure = (int(row[key]) for key in ('peak', 'publications', 'pressure'))
        if 'inline_records' in row:
            inline = int(row['inline_records'])
            capacity_ok = inline > 0 and not inline & (inline - 1) and 'capacity' not in row
        else:
            # Historical fixed-depth owner lane reports.
            capacity_ok = int(row.get('capacity', 0)) == 32 and peak <= 32
        if not capacity_ok or not 0 <= peak <= publications or pressure < 0:
            raise ValueError('invalid owner occupancy')
    timers = records(text, 'network-bench-timers ')
    if sorted(int(r['owner']) for r in timers) != list(range(max(2, owners))):
        raise ValueError('missing timer lateness')
    placements = re.findall(r'network-srv: worker=(\d+) cpu=(\d+) socket-owners=(\d+) NICs=(\d+) placement verified', text)
    if sorted(tuple(map(int, row)) for row in placements) != [(i, i % 2, owners, 2) for i in range(max(2, owners))]:
        raise ValueError('invalid stack placement')
    nic_placement = re.findall(r'nic: instance=(\d+) queue=(\d+) cpu=(\d+) placement verified', text)
    instances = sorted({int(r[0]) for r in nic_placement})
    if len(instances) != 2 or sorted(tuple(map(int, r)) for r in nic_placement) != [
            (identity, i, i % 2) for identity in instances for i in range(owners)]:
        raise ValueError('invalid NIC placement')
    nic = records('\n'.join(line for line in text.splitlines() if line.startswith('nic: queue=')) + '\n', 'nic: ')
    if sorted((int(r['instance']), int(r['queue'])) for r in nic) != [
            (identity, i) for identity in instances for i in range(owners)]:
        raise ValueError('missing NIC traffic counters')
    if any(int(r['shared-TX']) <= 0 or int(r['shared-RX']) <= 0 or int(r['drops']) for r in nic):
        raise ValueError('unexercised queue or NIC drops')
    frames = records(text, 'network-srv: frames ')
    if (sorted(int(r['owner']) for r in frames) != list(range(max(2, owners))) or
            any(int(r['drops']) or int(r['handoffs']) < 0 for r in frames)):
        raise ValueError('missing frame handoffs or steering drops')
    return {'config': configs[0], 'tuning': tuning[0], 'wait_qualification': gates, 'owner_waits': waits,
            'samples': rows, 'process_accounting': cpu, 'owner_queues': queues,
            'timers': timers, 'nic_traffic': nic, 'frame_handoffs': frames}


def thread_cpu(process, affinity):
    """Host CPU ticks. vCPU user ticks include guest execution; do not subtract
    unrelated guest process samples from them and call the difference overhead."""
    return [dict(tid=row['tid'], name=row['name'],
                 ticks=list(map(int, Path(f"/proc/{process.pid}/task/{row['tid']}/stat")
                                 .read_text().rsplit(')', 1)[1].split()[11:13])))
            for row in verify_affinity(process, affinity)]


def source_hashes():
    names = subprocess.check_output(['git', 'ls-files', '-z', '--cached', '--others', '--exclude-standard']).split(b'\0')
    return {os.fsdecode(name): hashlib.sha256(Path(os.fsdecode(name)).read_bytes()).hexdigest()
            for name in names if name and Path(os.fsdecode(name)).is_file()}


def run(args):
    interfaces = {name for _, name in socket.if_nameindex()}
    mapping = Path('/proc/self/uid_map').read_text().split()
    if interfaces != {'lo'} or len(mapping) != 3 or mapping[0] != '0' or mapping[1] == '0' or mapping[2] != '1':
        raise RuntimeError('requires a fresh explicit unshare -Urn namespace')
    pins, helpers = cpu_list(args.vcpu_cpus), cpu_list(args.helper_cpus)
    topology = host_topology()
    validate_pins(pins, helpers, topology)
    if len(pins) != 2:
        raise ValueError('performance evidence requires exactly two vCPUs')
    args.output.mkdir(parents=True, exist_ok=True)
    result_path = args.output / 'results.json'
    result_path.unlink(missing_ok=True)
    original = os.sched_getaffinity(0)
    os.sched_setaffinity(0, helpers)
    queues = []
    peer = process = qmp = None
    with tempfile.TemporaryDirectory(prefix='tunix-network-bench-') as temporary:
        temporary = Path(temporary)
        serial = args.output.resolve() / 'serial.log'
        serial.unlink(missing_ok=True)
        command = [str(LOCAL_QEMU), '-machine', 'q35,kernel-irqchip=split', '-accel', 'kvm',
                   *native_wait_args('host,migratable=off', args.require_backend),
                   '-smp', '2', '-m', str(GUEST_MEMORY_MIB),
                   '-drive', f'file={args.disk.resolve()},format=raw,if=ide,index=0',
                   '-boot', 'c', '-display', 'none', '-monitor', 'none', '-serial', f'file:{serial}',
                   '-qmp', f'unix:{temporary}/qmp,server=on,wait=off',
                   '-qtest', f'unix:{temporary}/qtest,server=on,wait=off', '-qtest-log', '/dev/null',
                   '-S', '-nic', 'none', '-snapshot', '-no-reboot', '-no-shutdown',
                   '-device', ('amd-iommu,id=vi,dma-remap=on,intremap=on,xtsup=on,device-iotlb=off'
                               if args.vendor == 'amd' else 'intel-iommu,id=vi,intremap=on'),
                   '-fw_cfg', 'name=opt/tunix/iommu,string=q35-isolated-v1']
        try:
            for port in range(2):
                name = f'tunixnic{port}'
                queue = Queues(name, args.owners)
                queues.append(queue)
                Path(f'/proc/sys/net/ipv6/conf/{name}/disable_ipv6').write_text('0\n' if args.family == 6 else '1\n')
                if args.family == 6:
                    # The peer is statically addressed. Avoid implicit host DAD/
                    # router discovery before the guest's RX lanes are admitted.
                    Path(f'/proc/sys/net/ipv6/conf/{name}/addr_gen_mode').write_text('1\n')
                    Path(f'/proc/sys/net/ipv6/conf/{name}/accept_ra').write_text('0\n')
                    Path(f'/proc/sys/net/ipv6/conf/{name}/router_solicitations').write_text('0\n')
                for parts in (['link', 'set', name, 'address', '02:00:00:00:00:02'],
                              ['address', 'add', f'10.0.{11+port}.2/24', 'dev', name],
                              ['neigh', 'replace', f'10.0.{11+port}.1', 'lladdr',
                               f'52:54:00:12:34:{0x56+port:02x}', 'nud', 'permanent', 'dev', name]):
                    subprocess.run(['ip', *parts], check=True, capture_output=True)
                if args.family == 6:
                    for parts in (['-6', 'address', 'add', 'fe80::2/64', 'dev', name, 'nodad'],):
                        subprocess.run(['ip', *parts], check=True, capture_output=True)
                command += ['-device', f'pcie-root-port,id=rp{port},bus=pcie.0,addr={port+3},chassis={port+1}',
                            '-device', f'virtio-net-pci,disable-legacy=on,iommu_platform=on,ats=off,mq=on,vectors=2,id=nic{port},bus=rp{port},addr=0,romfile=,mac=52:54:00:12:34:{0x56+port:02x},netdev=wire{port}',
                            '-netdev', f'tap,id=wire{port},fds={":".join(str(fd) for fd in queue.fds)},vhost=off']
            peer = subprocess.Popen([str(args.peer.resolve())] + (['--ipv6'] if args.family == 6 else []), stdin=subprocess.PIPE,
                                    stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
            if not select.select([peer.stdout], [], [], 10)[0] or peer.stdout.readline().strip() != 'network-bench-peer: ready':
                raise RuntimeError('Linux peer failed to become ready')
            from build_profile import capture
            metadata = dict(command=command, build_profile=capture(args.disk), topology=topology, host=platform.uname()._asdict(),
                            source_sha256=source_hashes(), qemu_sha256=hashlib.sha256(LOCAL_QEMU.read_bytes()).hexdigest(),
                            image_sha256=hashlib.sha256(args.disk.read_bytes()).hexdigest(),
                            revision=subprocess.check_output(['git', 'rev-parse', 'HEAD'], text=True).strip(),
                            diff=subprocess.check_output(['git', 'diff'], text=True),
                            load_before=os.getloadavg(), peer_sha256=hashlib.sha256(args.peer.read_bytes()).hexdigest(),
                            note='Two vCPUs. Owner count is logical concurrency, not dedicated cores. '
                                 'Samples include client close/join; CPU/RSS snapshots bracket each sample, '
                                 'exclude warmup, and are separate process observations. UDP/TCP echo latency '
                                 'includes the native Linux peer and QEMU TAP. Churn includes connect, echo, '
                                 'peer-first FIN and close. Bytes/s counts one payload direction, not wire rate. '
                                 'No forced TAP queue mapping or RSS offload. Pinning does not isolate host work.')
            (args.output/'metadata.json').write_text(json.dumps(metadata, indent=2)+'\n')
            with (args.output/'qemu.stderr').open('w') as error:
                process = subprocess.Popen(command, pass_fds=tuple(fd for q in queues for fd in q.fds), stdout=error, stderr=error)
                for queue in queues: queue.close()
                evidence = pci_group_fixture.configure(temporary/'qtest', True, ports=(3, 4))
                (args.output/'acs.json').write_text(json.dumps(evidence, indent=2)+'\n')
                qmp = Qmp(temporary/'qmp', process)
                affinity = pin_vcpus(qmp, process, pins, helpers)
                pin_helpers(process, affinity)
                qmp.command('cont')
                deadline = time.monotonic() + args.timeout
                previous = ''
                affinity_ready = False
                recovery_reported = False
                while time.monotonic() < deadline:
                    if process.poll() is not None:
                        raise RuntimeError('QEMU exited')
                    text = SGR.sub(b'', serial.read_bytes()).decode(errors='replace') if serial.exists() else ''
                    if 'FAILED' in text or '[panic]' in text:
                        time.sleep(.25)  # Retain concurrent owner diagnostics before termination.
                        raise RuntimeError('guest failure; see serial.log')
                    if not recovery_reported:
                        recovery = re.search(r'^network-bench: waiting for IPv4 recovery [^\n]*\n', text,
                                             re.MULTILINE)
                        if recovery:
                            print(recovery[0].strip(), flush=True)
                            recovery_reported = True
                    if 'network-bench-config ' in text and not affinity_ready:
                        qmp.command('stop')
                        paused = SGR.sub(b'', serial.read_bytes()).decode(errors='replace')
                        if records(paused, 'network-bench '):
                            raise RuntimeError('missed pre-measurement affinity gate')
                        # Both families start host traffic only after all native
                        # queue enrollments exist; boot-time link chatter is not
                        # benchmark packet loss. Keep the same gate for IPv4/6.
                        for port in range(2):
                            subprocess.run(['ip', 'link', 'set', f'tunixnic{port}', 'up'],
                                           check=True, capture_output=True)
                        affinity['boot_helpers_moved'] = pin_helpers(process, affinity)
                        affinity['measurement_start'] = verify_affinity(process, affinity)
                        affinity['cpu_start'] = thread_cpu(process, affinity)
                        affinity_ready = True
                        qmp.command('cont')
                    if 'network-bench: passed' in text:
                        if not affinity_ready: raise RuntimeError('missing affinity gate')
                        break
                    rows = records(text, 'network-bench ')
                    if rows and str(len(rows)) != previous:
                        previous = str(len(rows))
                        print(f'measured samples: {len(rows)}/65', flush=True)
                    time.sleep(.1)
                else:
                    raise RuntimeError('benchmark deadline; see serial.log')
                qmp.command('stop')
                affinity['after'] = verify_affinity(process, affinity)
                affinity['cpu_end'] = thread_cpu(process, affinity)
                affinity['ticks_per_second'] = os.sysconf('SC_CLK_TCK')
                affinity['verified'] = True
                (args.output/'affinity.json').write_text(json.dumps(affinity, indent=2)+'\n')
                result = parse(text, args.owners, args.require_backend, args.family)
                peer_output, peer_error = peer.communicate('q', timeout=10)
                (args.output/'peer.log').write_text(peer_output + peer_error)
                if peer.returncode:
                    raise RuntimeError('Linux peer failure')
                result.update(affinity=affinity, host_load_after=os.getloadavg(), peer=peer_output)
                result_path.write_text(json.dumps(result, indent=2)+'\n')
                print('network-bench: validated pinned results', flush=True)
        finally:
            if qmp: qmp.close()
            for child in (process, peer):
                if child and child.poll() is None:
                    child.terminate()
                    try: child.wait(timeout=5)
                    except subprocess.TimeoutExpired: child.kill(); child.wait()
            for queue in queues: queue.close()
            os.sched_setaffinity(0, original)


def main():
    parser = argparse.ArgumentParser(__doc__)
    parser.add_argument('--disk', type=Path, required=True)
    parser.add_argument('--peer', type=Path, default=Path('build/network-benchmark-peer'))
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--family', type=int, choices=[4, 6], default=4)
    parser.add_argument('--owners', type=int, choices=[1, 2, 4, 8, 16], required=True)
    parser.add_argument('--vendor', choices=['amd', 'intel'], default='amd')
    parser.add_argument('--vcpu-cpus', default='1,2')
    parser.add_argument('--helper-cpus', default='0,8,16,24')
    parser.add_argument('--require-backend', choices=['mwaitx', 'waitpkg'])
    parser.add_argument('--timeout', type=int, default=300)
    args = parser.parse_args()
    args.require_backend = native_wait_profile(args.require_backend)
    run(args)


if __name__ == '__main__':
    main()
