#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Aggregate QEMU NVMe traces; outstanding means IO-command entry to CQ enqueue.

These are emulator observations, not guest SQ depth or physical-device latency.
No timestamp correlation is inferred from the trace's textual order.
"""
import argparse
import collections
import hashlib
import json
import re
from pathlib import Path


def summarize(path):
    sizes = {'read': collections.Counter(), 'write': collections.Counter()}
    opcodes = collections.Counter()
    outstanding = set()
    peak = duplicate = unmatched = 0
    digest = hashlib.sha256()
    with path.open('rb') as stream:
        for raw in stream:
            digest.update(raw)
            line = raw.decode(errors='replace')
            command = re.search(r'pci_nvme_io_cmd cid (\d+) nsid \S+ sqid (\d+) opc (0x[0-9a-f]+)', line)
            if command:
                cid, qid, opcode = command.groups()
                key = (int(qid), int(cid))
                duplicate += key in outstanding
                outstanding.add(key)
                peak = max(peak, len(outstanding))
                opcodes[int(opcode, 16)] += 1
            done = re.search(r'pci_nvme_enqueue_req_completion cid (\d+) cqid (\d+)', line)
            if done and int(done[2]):
                key = (int(done[2]), int(done[1]))
                unmatched += key not in outstanding
                outstanding.discard(key)
            transfer = re.search(r'pci_nvme_(read|write) .* count (\d+) ', line)
            if transfer:
                sizes[transfer[1]][int(transfer[2])] += 1
    return {'trace_sha256': digest.hexdigest(), 'opcodes': dict(opcodes),
            'sizes': {k: dict(sorted(v.items())) for k, v in sizes.items()},
            'backend_peak_outstanding': peak, 'outstanding_at_stop': len(outstanding),
            'duplicate_submissions': duplicate, 'unmatched_completions': unmatched}


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('trace', type=Path)
    print(json.dumps(summarize(parser.parse_args().trace), indent=2))
