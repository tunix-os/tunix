#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Record bounded, timestamped Linkr screenshots; never send keyboard/mouse input."""
import argparse
from datetime import datetime, timezone
import hashlib
import ipaddress
import json
import math
import os
from pathlib import Path
import tempfile
import time
import urllib.error
import urllib.request


class NoRedirect(urllib.request.HTTPRedirectHandler):
    def redirect_request(self, *args, **kwargs):
        return None  # Never forward the authorization header to another endpoint.


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, default=Path('build/linkr'))
    parser.add_argument('--seconds', type=float, default=900)
    parser.add_argument('--fps', type=float, default=5)
    parser.add_argument('--max-mib', type=int, default=256)
    parser.add_argument('--image', type=Path, help='payload whose hash belongs to this recording')
    args = parser.parse_args()
    if not (math.isfinite(args.seconds) and 1 <= args.seconds <= 3600 and
            math.isfinite(args.fps) and .1 <= args.fps <= 10 and 1 <= args.max_mib <= 4096):
        parser.error('seconds: 1..3600; fps: 0.1..10; max-mib: 1..4096')
    try:
        address = ipaddress.ip_address(os.environ['Linkr_IP'])
        token = os.environ['Linkr_TOKEN']
        if not token or '\r' in token or '\n' in token:
            raise ValueError()
    except (KeyError, ValueError):
        parser.error('set Linkr_IP to an IP address and Linkr_TOKEN to a nonempty token')
    host = f'[{address}]' if address.version == 6 else str(address)
    request = urllib.request.Request(f'http://{host}:80/api/public/snapshot',
                                     headers={'Authorization': 'token ' + token})
    opener = urllib.request.build_opener(urllib.request.ProxyHandler({}), NoRedirect())
    payload_hash = hashlib.sha256(args.image.read_bytes()).hexdigest() if args.image else None
    args.output.mkdir(parents=True, exist_ok=True)
    output = Path(tempfile.mkdtemp(prefix='recording-', dir=args.output)).resolve()
    start = time.monotonic()
    summary = dict(started_utc=datetime.now(timezone.utc).isoformat(), requested_fps=args.fps,
                   requested_seconds=args.seconds, image_sha256=payload_hash,
                   captures=0, failures=0, saved_bytes=0, stop='duration')
    previous_hash, previous_file = None, None
    print(f'Recording: {output}', flush=True)
    try:
        with (output / 'frames.jsonl').open('w', buffering=1) as journal:
            sequence = 0
            while time.monotonic() - start < args.seconds:
                began = time.monotonic()
                record = dict(sequence=sequence, seconds=began - start,
                              utc=datetime.now(timezone.utc).isoformat())
                sequence += 1
                try:
                    with opener.open(request, timeout=min(5, args.seconds - (began - start))) as response:
                        data = response.read((8 << 20) + 1)
                    if len(data) > 8 << 20 or not data.startswith(b'\xff\xd8') or not data.endswith(b'\xff\xd9'):
                        raise ValueError('invalid JPEG')
                    digest = hashlib.sha256(data).hexdigest()
                    if digest != previous_hash:
                        if summary['saved_bytes'] + len(data) > args.max_mib << 20:
                            summary['stop'] = 'disk-budget'
                            record['error'] = 'disk-budget'
                            journal.write(json.dumps(record) + '\n')
                            break
                        previous_file = f'frame-{sequence:06d}.jpg'
                        (output / previous_file).write_bytes(data)
                        summary['saved_bytes'] += len(data)
                        previous_hash = digest
                    record.update(file=previous_file, sha256=digest, bytes=len(data))
                    summary['captures'] += 1
                except urllib.error.HTTPError as error:
                    record['error'] = f'HTTP {error.code}'
                    summary['failures'] += 1
                except (OSError, ValueError, urllib.error.URLError) as error:
                    # Exception messages can contain URLs or other request data.
                    record['error'] = type(error).__name__
                    summary['failures'] += 1
                record['request_seconds'] = time.monotonic() - began
                journal.write(json.dumps(record) + '\n')
                delay = min(start + args.seconds - time.monotonic(),
                            1 / args.fps - (time.monotonic() - began))
                if delay > 0:
                    time.sleep(delay)
    except KeyboardInterrupt:
        summary['stop'] = 'interrupted'
    finally:
        summary['elapsed_seconds'] = time.monotonic() - start
        summary['achieved_fps'] = summary['captures'] / summary['elapsed_seconds']
        (output / 'summary.json').write_text(json.dumps(summary, indent=2) + '\n')
        print(json.dumps(summary), flush=True)
    if not summary['captures']:
        raise SystemExit(1)


if __name__ == '__main__':
    main()
