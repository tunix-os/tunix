#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Bounded two-vCPU Q35 DMA isolation qualification; retains failure evidence."""
from qemu_platform import GUEST_MEMORY_MIB
import argparse
import json
from pathlib import Path
import subprocess
import socket
import tempfile
import time

from smoke import LOCAL_QEMU, SGR
import uefi
import pci_group_fixture
from iommu_queue_fixture import QueueFixture


def qmp_commands(path, commands, timeout=3):
    results = []
    with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as connection:
        connection.settimeout(timeout)
        connection.connect(str(path))
        with connection.makefile('rwb') as stream:
            if 'QMP' not in json.loads(stream.readline()):
                raise RuntimeError('invalid QMP greeting')
            for name, arguments in [('qmp_capabilities', {}), *commands]:
                stream.write(json.dumps({'execute': name, 'arguments': arguments}).encode() + b'\n')
                stream.flush()
                while True:
                    response = json.loads(stream.readline())
                    if 'error' in response:
                        raise RuntimeError(str(response['error']))
                    if 'return' in response:
                        results.append(response['return'])
                        break
                if name == 'human-monitor-command':
                    time.sleep(.15)
    return results[1:]


def require_runtime_evidence(args, text, label, vendor):
    if ('iommu: whole-unit handoff epoch=' not in text or
            text.count('pci: provider acquired epoch=') != 2):
        raise RuntimeError(f'{label}: missing generic acquisition/whole-unit handoff evidence')
    if args.multi_unit and (sum(line.startswith('iommu: whole-unit handoff ') and line.endswith('units=2')
                                for line in text.splitlines()) != 2 or
                            not all(marker in text for marker in [
                                'iommu: wrong live engine rejected completion; owner completed',
                                'iommu: cross-unit requester attachment refused before publication',
                                'iommu: cross-unit MSI and non-owner IOAPIC routes refused'])):
        raise RuntimeError(f'{label}: missing two-engine handoff/completion evidence')
    if args.multi_segment:
        for marker in ('0000:01:00.0 device [1234:11e8]',
                       '0001:01:00.0 device [1234:11e8]',
                       'segment=1 buses=0..15 access=ECAM discovery=complete',
                       'iommu: resolved sources=0x100,0x100'):
            if marker not in text:
                raise RuntimeError(f'{label}: missing independent segment evidence {marker}')
    if vendor == 'intel':
        width = args.intel_aw_bits
        marker = f'iommu: VT-d second-stage address width={width} levels={4 if width == 48 else 3}'
        if text.count(marker) != (2 if args.multi_unit else 1):
            raise RuntimeError(f'{label}: missing selected VT-d walk evidence')
    if not args.require_acpi_runtime:
        return
    required = ['runtime retained profile=hardware',
                'firmware resource reservations=',
                'native-control=0 firmware retains services',
                'runtime GPE handlers enabled']
    if args.interrupts:
        required += ['SCI delivery and callbacks paused for remapper transition']
    for marker in required:
        if marker not in text:
            raise RuntimeError(f'{label}: missing live ACPI evidence {marker}')


def run(args, vendor):
    label = f'{"uefi" if args.uefi else "bios"}-{vendor}'
    if args.retirement:
        label += '-' + args.retirement
    if args.group_denial:
        label += '-group-denial'
    if args.queue_pressure:
        label += '-queue-pressure'
    if args.multi_segment:
        label += '-segments'
    if args.intx:
        label += '-intx'
    if args.multi_unit:
        label += '-multi-unit'
    if args.multifunction:
        label += '-multifunction'
    if args.service_quarantine:
        label += '-service-quarantine'
    args.output.mkdir(parents=True, exist_ok=True)
    serial = (args.output / f'{label}.serial').resolve()
    serial.unlink(missing_ok=True)
    with tempfile.TemporaryDirectory(prefix='tunix-iommu-') as work:
        qmp = Path(work) / 'qmp.sock'
        qtest = Path(work) / 'qtest.sock'
        queue = QueueFixture(qmp, qtest, args.output / f'{label}.queue.json', qmp_commands, args.multi_unit, vendor) if args.queue_pressure else None
        command = [str(LOCAL_QEMU), '-machine', 'q35,kernel-irqchip=split',
                   '-accel', 'kvm', '-cpu', 'host,migratable=off', '-smp', '2', '-m', args.memory,
                   '-drive', f'file={args.disk.resolve()},format=raw,if=ide,index=0',
                   '-boot', 'c', '-display', 'none', '-monitor', 'none', '-serial', f'file:{serial}',
                   '-qmp', f'unix:{qmp},server=on,wait=off',
                   '-nic', 'none', '-snapshot', '-no-reboot', '-no-shutdown',
                   '-device', 'pcie-root-port,id=rp1,bus=pcie.0,addr=2,chassis=1',
                   '-device', 'pcie-pci-bridge,id=bridge1,bus=rp1',
                   '-device', 'edu,id=edu0,bus=bridge1,addr=1',
                   '-device', 'pcie-root-port,id=rp2,bus=pcie.0,addr=3,chassis=2',
                   '-device', 'pcie-pci-bridge,id=bridge2,bus=rp2',
                   '-device', 'edu,id=edu1,bus=bridge2,addr=1',
                   '-device', f'intel-iommu,id=vi,intremap=on,aw-bits={args.intel_aw_bits}' if vendor == 'intel' else 'amd-iommu,id=vi,dma-remap=on,intremap=on,xtsup=on,device-iotlb=off',
                   *uefi.flags(args, work)]
        if args.intx:
            command = [part.replace('addr=2,chassis=1', 'addr=4,chassis=1')
                       .replace('addr=3,chassis=2', 'addr=8,chassis=2') for part in command]
        if args.multi_unit:
            model = (f'intel-iommu,id=vi,intremap=on,aw-bits={args.intel_aw_bits}' if vendor == 'intel' else
                     'amd-iommu,id=vi,dma-remap=on,intremap=on,xtsup=on,device-iotlb=off')
            index = command.index(model)
            del command[index - 1:index + 1]
            index = command.index('-device')
            command[index:index] = ['-device', model + ',tunix-split-devfn=24' + (',tunix-secondary-segment=on' if args.multi_segment else '')]
        if args.multi_segment:
            command += ['-debugcon', f'file:{(args.output / (label + ".firmware.log")).resolve()}', '-global', 'isa-debugcon.iobase=0x402']
            command = [part.replace('id=rp2,bus=pcie.0', 'id=rp2,bus=tunix-pcie.1') for part in command]
        if args.userspace:
            # Direct endpoints behind ACS-capable ports avoid conventional-bridge
            # alias groups. Configure only this explicit preboot emulator fixture.
            for bridge in ('pcie-pci-bridge,id=bridge1,bus=rp1',
                           'pcie-pci-bridge,id=bridge2,bus=rp2'):
                index = command.index(bridge)
                del command[index - 1:index + 1]
            command = [part.replace('bus=bridge1,addr=1', 'bus=rp1,addr=0')
                       .replace('bus=bridge2,addr=1', 'bus=rp2,addr=0') for part in command]
            if args.multifunction:
                command = [part.replace('edu,id=edu0,bus=rp1,addr=0',
                                        'edu,id=edu0,bus=rp1,addr=0,multifunction=on')
                           .replace('edu,id=edu1,bus=rp2,addr=0',
                                    'edu,id=edu1,bus=rp1,addr=0.1') for part in command]
            command += ['-S', '-qtest', f'unix:{qtest},server=on,wait=off',
                        '-qtest-log', str((args.output / f'{label}.qtest.log').resolve())]
        if args.trace:
            command += ['-trace', f'enable={"amdvi" if vendor == "amd" else "vtd"}_*,file={(args.output / (label + ".trace")).resolve()}']
        (args.output / f'{label}.command.json').write_text(json.dumps(command, indent=2) + '\n')
        with (args.output / f'{label}.qemu.log').open('w') as log:
            process = subprocess.Popen(command, stdout=log, stderr=log)
            try:
                if args.userspace:
                    evidence = pci_group_fixture.configure(qtest, not args.group_denial, args.multi_segment)
                    (args.output / f'{label}.groups.json').write_text(json.dumps(evidence, indent=2) + '\n')
                    qmp_commands(qmp, [('cont', {})])
                injected = False
                posted_injected = posted_verified = False
                profile_selected = False
                role_profile = role_injected = False
                dma_before = None
                deadline = time.monotonic() + args.timeout
                while time.monotonic() < deadline:
                    text = SGR.sub(b'', serial.read_bytes()).decode(errors='replace') if serial.exists() else ''
                    if queue:
                        queue.poll(text)
                    if not role_profile and 'service-device: QEMU role retirement profile ready' in text:
                        qmp_commands(qmp, [('human-monitor-command', {'command-line': 'sendkey ' + key})
                                          for key in [('q' if args.service_quarantine else 'n'), 'ret']])
                        role_profile = True
                    if args.service_quarantine and not role_injected and 'service-device: QEMU role readback injection ready' in text:
                        path = '/machine/peripheral/edu0'
                        values = qmp_commands(qmp, [
                            ('qom-set', {'path': path, 'property': 'tunix-readback-failure', 'value': 1}),
                            ('qom-get', {'path': path, 'property': 'tunix-readback-failure'}),
                        ])
                        if values[1] != 1:
                            raise RuntimeError('role readback injection mismatch')
                        (args.output / f'{label}.injection.json').write_text(json.dumps({
                            'path': path, 'property': 'tunix-readback-failure', 'readback': values[1],
                        }, indent=2) + '\n')
                        qmp_commands(qmp, [('human-monitor-command', {'command-line': 'sendkey ' + key})
                                          for key in ['q', 'ret']])
                        role_injected = True
                    if args.retirement and not profile_selected and 'device-user: QEMU retirement profile ready' in text:
                        key = {'quarantine': 'q', 'readback': 'r', 'timeout': 't', 'overflow': 'm' if args.multi_unit else 'o'}[args.retirement]
                        qmp_commands(qmp, [('human-monitor-command', {'command-line': 'sendkey ' + key}),
                                          ('human-monitor-command', {'command-line': 'sendkey ret'})])
                        profile_selected = True
                    if args.retirement and not posted_injected and 'device-user: QEMU posted-write injection ready' in text:
                        path = '/machine/peripheral/edu0'
                        results = qmp_commands(qmp, [
                            ('qom-set', {'path': path, 'property': 'tunix-posted-delay-ms', 'value': 5000}),
                            ('qom-get', {'path': path, 'property': 'tunix-posted-delay-ms'}),
                        ])
                        if results[1] != 5000:
                            raise RuntimeError('posted-write fixture readback mismatch')
                        qmp_commands(qmp, [('human-monitor-command', {'command-line': 'sendkey ' + key})
                                          for key in ['p', 'ret']])
                        posted_injected = True
                    if posted_injected and not posted_verified and 'device-user: posted-write retirement and safe reuse passed' in text:
                        values = qmp_commands(qmp, [('qom-get', {'path': '/machine/peripheral/edu0', 'property': prop})
                                                  for prop in ['tunix-posted-delay-ms', 'tunix-posted-flushes']])
                        if values != [0, 1]:
                            raise RuntimeError(f'posted-write flush evidence missing: {values}')
                        (args.output / f'{label}.posted-write.json').write_text(json.dumps({
                            'configured_delay_ms': 5000, 'remaining_one_shot_delay_ms': values[0],
                            'readback_flushes': values[1], 'guest_safe_reuse': True,
                        }, indent=2) + '\n')
                        posted_verified = True
                    if args.retirement and not injected and 'device-user: QEMU retirement injection ready' in text:
                        device_fault = args.retirement in ('quarantine', 'readback')
                        path = '/machine/peripheral/' + ('edu1' if device_fault else 'vi')
                        if args.multi_unit and not device_fault:
                            path += '/tunix-secondary'
                        prop = 'tunix-dma-delay-ms' if device_fault else 'tunix-qi-stall'
                        value = 5000 if device_fault else True
                        if args.retirement == 'overflow':
                            prop = 'tunix-fault-overflow'
                            qmp_commands(qmp, [('stop', {})])
                        if device_fault:
                            dma_before = qmp_commands(qmp, [('qom-get', {'path': path, 'property': prop})
                                for prop in ['tunix-dma-completions', 'tunix-dma-failures']])
                        results = qmp_commands(qmp, [
                            ('qom-set', {'path': path, 'property': prop, 'value': value}),
                            ('qom-get', {'path': path, 'property': prop}),
                        ])
                        if results[1] != value:
                            raise RuntimeError('fault injection readback mismatch')
                        if args.retirement == 'overflow':
                            qmp_commands(qmp, [('cont', {})])
                        if args.retirement == 'readback':
                            readback = qmp_commands(qmp, [
                                ('qom-set', {'path': path, 'property': 'tunix-readback-failure', 'value': 1}),
                                ('qom-get', {'path': path, 'property': 'tunix-readback-failure'}),
                            ])
                            if readback[1] != 1:
                                raise RuntimeError('readback-failure fixture mismatch')
                        (args.output / f'{label}.injection.json').write_text(json.dumps({
                            'path': path, 'property': prop, 'value': value, 'readback': results[1],
                            'dma_before': dma_before,
                            'missing_readback': args.retirement == 'readback',
                        }, indent=2) + '\n')
                        qmp_commands(qmp, [('human-monitor-command', {'command-line': 'sendkey ' + key})
                                          for key in [{'quarantine': 'q', 'readback': 'r', 'timeout': 't', 'overflow': 'm' if args.multi_unit else 'o'}[args.retirement], 'ret']])
                        injected = True
                    if (args.retirement == 'timeout' and
                            'IOMMU containment uncertain; all backing retained' in text and
                            'vector=0x0000000000000002' in text):
                        required = ['device-user: retained quota/generation/reclamation passed',
                                    'iommu: queued completion timed out; publication retained',
                                    'device: containment stop DMA bytes=8192; bus masters disabled']
                        if not injected or not posted_verified or not all(marker in text for marker in required) or 'keytest: ready>' in text:
                            raise RuntimeError(f'{label}: incomplete invalidation timeout evidence')
                        require_runtime_evidence(args, text, label, vendor)
                        print(f'PASS {label}: stalled real invalidation queue, peer fatal NMI, 8192 DMA bytes retained')
                        return
                    if 'device-user: FAILED' in text:
                        raise RuntimeError(f'{label}: guest device test failed, see {serial}')
                    if args.fault_overflow and 'laboratory isolation failed; hardware/backing retained' in text:
                        required = ['iommu: MSI source validation, compatibility rejection, coalescing and IOAPIC migration verified',
                                    ('iommu: VT-d fault-status=0x3' if vendor == 'intel' else
                                     'iommu: AMD-Vi event-log overflow status='),
                                    'iommu: fault overflow contained; all EDU bus masters disabled; backing retained']
                        if not all(marker in text for marker in required) or 'keytest: ready>' in text:
                            raise RuntimeError(f'{label}: incomplete overflow containment evidence')
                        require_runtime_evidence(args, text, label, vendor)
                        print(f'PASS {label}: expected fault overflow fail-stop; DMA backing retained')
                        return
                    if 'keytest: ready>' in text:
                        break
                    # The serial file can end halfway through the expected panic.
                    # Wait for its newline before classifying an overflow-profile failure.
                    panic = '[panic]' in text
                    if args.fault_overflow and panic:
                        panic = '\n' in text.split('[panic]', 1)[1]
                    if process.poll() is not None or panic or 'laboratory isolation failed; hardware/backing retained' in text:
                        raise RuntimeError(f'{label}: failed, see {serial}')
                    time.sleep(.1)
                else:
                    raise RuntimeError(f'{label}: timed out, see {serial}')
                if args.retirement == 'timeout':
                    raise RuntimeError(f'{label}: invalidation timeout profile reached userspace')
                if args.service_quarantine:
                    required = ['service-device: collected quarantine retains role and 8192 bytes; peer restart passed',
                                'service-device: two live grants and role-wide ceiling passed',
                                'service-device: role budgets, protected startup, copied/shared DMA and restart passed']
                    if not role_injected or not all(marker in text for marker in required) or '[panic]' in text:
                        raise RuntimeError(f'{label}: incomplete role quarantine evidence')
                    require_runtime_evidence(args, text, label, vendor)
                    print(f'PASS {label}: reaped role retains hardware budget; independent role restarts')
                    return
                if queue:
                    queue.verify(text)
                if args.retirement == 'overflow':
                    required = ['device: fault-log overflow contained to unit; grants closed, translation retained',
                                'device-user: unit overflow revoked both drivers and preserved OS progress',
                                'device-user: unit fault contained with two quarantined grants']
                    if args.multi_unit:
                        required = [required[0],
                                    'device-user: unaffected engine DMA/IRQ after peer overflow passed',
                                    'device-user: peer overflow isolated; unaffected engine regrant/retirement passed',
                                    'device-user: unit fault contained with one quarantined grant']
                    if not injected or not posted_verified or not all(marker in text for marker in required) or '[panic]' in text:
                        raise RuntimeError(f'{label}: incomplete unit-containment evidence')
                if args.group_denial:
                    required = ['isolation-groups=1 grants=0',
                                'service-device: platform group admission refused',
                                'device-user: catalog identity and manager scope attenuation passed',
                                'device: group admission refused',
                                'device-user: group isolation refusal and empty accounting passed']
                    if (not all(marker in text for marker in required) or '[panic]' in text or
                            'confined EDU service DMA/IRQ' in text):
                        raise RuntimeError(f'{label}: group refusal evidence missing')
                    require_runtime_evidence(args, text, label, vendor)
                    print(f'PASS {label}: merged catalog group refused; no user grant/backing retained')
                    return
                if args.retirement in ('quarantine', 'readback'):
                    required = ['device-user: revoke/close/death/fault/stale-mapping/exec passed',
                                'device-user: retained quota/generation/reclamation passed',
                                'device-user: late DMA blocked; quarantined arena retained',
                                'device-user: manager death revoked living driver',
                                'device-user: retirement and retained quarantine tests passed']
                    if not injected or not posted_verified or not all(marker in text for marker in required):
                        raise RuntimeError(f'{label}: incomplete retirement evidence')
                    if (args.retirement == 'readback' and
                            'device-user: missing readback refused reuse and retained backing' not in text):
                        raise RuntimeError(f'{label}: missing readback did not prevent reuse')
                    dma_after = qmp_commands(qmp, [('qom-get', {'path': '/machine/peripheral/edu1', 'property': prop})
                        for prop in ['tunix-dma-completions', 'tunix-dma-failures']])
                    if dma_before is None or dma_after != [value + 1 for value in dma_before]:
                        raise RuntimeError(f'{label}: late DMA callback/rejection missing: {dma_before} -> {dma_after}')
                    (args.output / f'{label}.late-dma.json').write_text(json.dumps({
                        'before': dma_before, 'after': dma_after,
                        'meaning': ['completed callbacks', 'failed PCI DMA transactions'],
                    }, indent=2) + '\n')
                if args.fault_overflow:
                    raise RuntimeError(f'{label}: overflow profile reached userspace')
                for marker in ['iommu: allowed bidirectional DMA and surrounding canaries verified',
                               'iommu: DMA permissions/unmapped/foreign/retired faults verified; canaries intact']:
                    if marker not in text:
                        raise RuntimeError(f'{label}: missing evidence {marker}')
                if 'iommu: ordered completion tokens and engine binding verified' not in text:
                    raise RuntimeError(f'{label}: missing completion ownership evidence')
                if args.userspace:
                    role_marker = ('service-device: sibling group excludes concurrent role grant' if args.multifunction
                                   else 'service-device: two live grants and role-wide ceiling passed')
                    if role_marker not in text:
                        raise RuntimeError(f'{label}: missing role ceiling/group evidence')
                    if not args.retirement and 'service-device: controlled grant independent of legacy manager lifetime passed' not in text:
                        raise RuntimeError(f'{label}: missing manager-independent role evidence')
                    if args.multifunction:
                        for marker in ['device-user: multifunction sibling lease denied without authority',
                                       'device-user: multifunction group exclusion and alternate-function DMA/IRQ reuse passed']:
                            if marker not in text:
                                raise RuntimeError(f'{label}: missing multifunction evidence {marker}')
                    if (args.retirement == 'quarantine' and
                            'device-user: status/revoke progressed during busy retirement' not in text):
                        raise RuntimeError(f'{label}: status/revoke blocked behind cleanup')
                    if (args.retirement == 'quarantine' and
                            'device-user: independent activation/DMA/IRQ/fault retirement during busy drain passed' not in text):
                        raise RuntimeError(f'{label}: independent device/fault progress not demonstrated')
                    for marker in ['device: catalog group gate ready',
                                   'service-device: inherited connection handoff, identity refresh and bounded supervision passed',
                                   'service-device: role budgets, protected startup, copied/shared DMA and restart passed',
                                   'device-user: catalog identity and manager scope attenuation passed',
                                   f'isolation-groups={2 if args.multifunction else 3} grants=0',
                                   'device-user: confined EDU service DMA/IRQ copied/shared requests passed',
                                   'device-user: grant/copyout/ownership/retirement tests passed',
                                   'device-user: grant-owned arena and single-FD setup rollback passed']:
                        if marker not in text:
                            raise RuntimeError(f'{label}: missing userspace evidence {marker}')
                if args.intx and 'pci-intx: shared remapped delivery, peer removal, stale tokens and rebind passed' not in text:
                    raise RuntimeError(f'{label}: missing shared INTx evidence')
                if args.require_high and 'iommu: DMA backing above 4 GiB verified' not in text:
                    raise RuntimeError(f'{label}: high backing not exercised')
                if args.interrupts:
                    marker = 'iommu: MSI source validation, compatibility rejection, coalescing and IOAPIC migration verified'
                    if marker not in text:
                        raise RuntimeError(f'{label}: missing interrupt evidence')
                    qmp_commands(qmp, [('human-monitor-command', {'command-line': f'sendkey {key}'})
                                       for key in ['h', 'i', 'ret']])
                    deadline = time.monotonic() + 5
                    while time.monotonic() < deadline:
                        text = SGR.sub(b'', serial.read_bytes()).decode(errors='replace')
                        if 'keytest: received: hi' in text:
                            break
                        time.sleep(.05)
                    else:
                        raise RuntimeError(f'{label}: remapped keyboard delivery failed')
                require_runtime_evidence(args, text, label, vendor)
                if args.require_acpi_runtime:
                    qmp_commands(qmp, [('system_powerdown', {})])
                    deadline = time.monotonic() + 5
                    while time.monotonic() < deadline:
                        text = SGR.sub(b'', serial.read_bytes()).decode(errors='replace')
                        if 'fixed power-button event' in text:
                            break
                        time.sleep(.02)
                    else:
                        raise RuntimeError(f'{label}: live ACPI SCI delivery failed')
                    if '[panic]' in text:
                        raise RuntimeError(f'{label}: panic after ACPI SCI')
                print(f'PASS {label}: real DMA translation, permissions, isolation and invalidation'
                      + ('; MSI isolation and remapped keyboard' if args.interrupts else ''))
            finally:
                if process.poll() is None:
                    process.terminate()
                    try:
                        process.wait(timeout=5)
                    except subprocess.TimeoutExpired:
                        process.kill()
                        process.wait()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--disk', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--vendor', choices=['intel', 'amd', 'both'], default='intel')
    parser.add_argument('--intel-aw-bits', type=int, choices=[39, 48], default=39)
    parser.add_argument('--memory', default=str(GUEST_MEMORY_MIB))
    parser.add_argument('--require-high', action='store_true')
    parser.add_argument('--retirement', choices=['quarantine', 'timeout', 'readback', 'overflow'])
    parser.add_argument('--userspace', action='store_true')
    parser.add_argument('--service-quarantine', action='store_true')
    parser.add_argument('--queue-pressure', action='store_true')
    parser.add_argument('--multi-segment', action='store_true')
    parser.add_argument('--multi-unit', action='store_true')
    parser.add_argument('--multifunction', action='store_true')
    parser.add_argument('--group-denial', action='store_true')
    parser.add_argument('--trace', action='store_true')
    parser.add_argument('--intx', action='store_true')
    parser.add_argument('--interrupts', action='store_true')
    parser.add_argument('--require-acpi-runtime', action='store_true')
    parser.add_argument('--fault-overflow', action='store_true')
    parser.add_argument('--timeout', type=float, default=90)
    uefi.arguments(parser)
    args = parser.parse_args()
    if args.multi_segment:
        args.multi_unit = True
        if not args.userspace or not args.interrupts:
            parser.error('--multi-segment requires --userspace --interrupts')
    if args.service_quarantine and (not args.userspace or not args.interrupts or args.retirement or
                                    args.group_denial or args.multifunction or args.queue_pressure or args.fault_overflow):
        parser.error('--service-quarantine requires --userspace --interrupts and excludes other injections')
    if args.multi_unit and (args.vendor == 'both' or args.multifunction or args.fault_overflow):
        parser.error('--multi-unit requires one vendor and separate ports, excludes fatal overflow')
    if args.multifunction and (not args.userspace or not args.interrupts or args.queue_pressure or args.retirement or args.group_denial or args.fault_overflow):
        parser.error('--multifunction requires --userspace --interrupts and excludes injections')
    if args.queue_pressure and (not args.userspace or not args.interrupts or args.retirement or args.group_denial or args.fault_overflow):
        parser.error('--queue-pressure requires --userspace --interrupts and excludes other injections')
    if args.group_denial and (not args.userspace or not args.interrupts or args.retirement or args.fault_overflow):
        parser.error('--group-denial requires --userspace --interrupts and excludes fault injection')
    if args.retirement and (not args.interrupts or not args.userspace or args.fault_overflow):
        parser.error('--retirement requires --interrupts --userspace and excludes --fault-overflow')
    if args.fault_overflow and not args.interrupts:
        parser.error('--fault-overflow requires --interrupts')
    for vendor in ['intel', 'amd'] if args.vendor == 'both' else [args.vendor]:
        run(args, vendor)


if __name__ == '__main__':
    main()
