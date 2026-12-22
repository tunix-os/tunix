# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Host coordination for tunix's opt-in live IOMMU queue-pressure test."""
import json
import re
import socket


class QueueFixture:
    def __init__(self, qmp, qtest, output, commands, multi_unit=False, vendor="intel"):
        self.qmp, self.qtest, self.output, self.commands = qmp, qtest, output, commands
        self.rounds = []
        self.multi_unit = multi_unit
        self.offsets = (0x2000, 0x2008) if vendor == "amd" else (0x80, 0x88)

    def consumer(self, stalled):
        path = '/machine/peripheral/vi' + ('/tunix-secondary' if self.multi_unit else '')
        args = {'path': path, 'property': 'tunix-qi-stall'}
        values = self.commands(self.qmp, [('qom-set', {**args, 'value': stalled}),
                                         ('qom-get', args)])
        if values[1] is not stalled:
            raise RuntimeError('queue consumer control readback mismatch')

    def registers(self, text, peer=False):
        field = 'peer-unit' if self.multi_unit and not peer else 'unit'
        match = re.search(r'iommu: resolved sources=\S+ (?:\S+ )*?' + field + r'=(0x[0-9a-fA-F]+)', text)
        if not match:
            raise RuntimeError('queue fixture missing discovered register base')
        base = int(match[1], 16)
        values = []
        with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as connection:
            connection.settimeout(3)
            connection.connect(str(self.qtest))
            with connection.makefile('rwb') as stream:
                for offset in self.offsets:
                    stream.write(f'readq {base + offset:#x}\n'.encode())
                    stream.flush()
                    response = stream.readline().decode().split()
                    if len(response) != 2 or response[0] != 'OK':
                        raise RuntimeError(f'queue register read failed: {response}')
                    values.append(int(response[1], 0))
        if any(value >= 4096 or value & 15 for value in values):
            raise RuntimeError(f'invalid live queue pointers: {values}')
        return {'head': values[0], 'tail': values[1],
                'used': ((values[1] - values[0]) & 4095) // 16}

    def acknowledge(self, key):
        self.commands(self.qmp, [('human-monitor-command', {'command-line': 'sendkey ' + k})
                                 for k in (key, 'ret')])

    def poll(self, text):
        number = len(self.rounds) + (not self.rounds or 'containment' in self.rounds[-1])
        if number > 3:
            return
        if f'device-queue: QEMU stall ready round={number}' in text and len(self.rounds) < number:
            self.consumer(True)
            before = self.registers(text)
            if before['used']:
                raise RuntimeError('queue was not drained before pressure injection')
            self.rounds.append({'round': number, 'stalled_readback': True, 'before': before})
            if self.multi_unit:
                primary = self.registers(text, peer=True)
                if primary['used']:
                    raise RuntimeError('independent queue was not drained')
                self.rounds[-1]['peer_before'] = primary
            self.save()
            self.acknowledge('u' if self.multi_unit else 's')
        if not self.rounds:
            return
        current = self.rounds[-1]
        if f'device-queue: QEMU full ready round={number}' in text and 'full' not in current:
            full = self.registers(text)
            if full['head'] != current['before']['head'] or full['used'] != 238:
                raise RuntimeError(f'queue did not retain 238 real descriptors: {full}')
            current['full'] = full
            self.save()
            self.acknowledge('f')
        marker = (f'device-queue: QEMU independent ready round={number}' if self.multi_unit else
                  f'device-queue: containment submitted round={number}')
        if marker in text and 'containment' not in current:
            contained = self.registers(text)
            if ('full' not in current or contained['head'] != current['full']['head']
                    or contained['used'] != (238 if self.multi_unit else 243)):
                raise RuntimeError(f'queue occupancy changed unexpectedly at retirement: {contained}')
            if self.multi_unit:
                primary = self.registers(text, peer=True)
                if primary['used'] or primary['head'] == current['peer_before']['head']:
                    raise RuntimeError('independent queue did not complete peer retirement')
                current['peer_retired'] = primary
            current['containment'] = contained
            self.consumer(False)
            current['resumed_readback'] = False
            self.save()
            if self.multi_unit:
                self.acknowledge('i')

    def save(self):
        self.output.write_text(json.dumps(self.rounds, indent=2) + '\n')

    def verify(self, text):
        if len(self.rounds) != 3 or not all('containment' in r for r in self.rounds):
            raise RuntimeError('incomplete queue pressure injection evidence')
        if self.multi_unit and not all('peer_retired' in r for r in self.rounds):
            raise RuntimeError('missing independent engine retirement evidence')
        for number in range(1, 4):
            if f'device-queue: backpressure containment retry DMA/IRQ passed round={number}' not in text:
                raise RuntimeError('missing guest queue recovery evidence')
        if 'device-queue: live queue wraparound and recovery passed' not in text:
            raise RuntimeError('missing guest queue completion evidence')
