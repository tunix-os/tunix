# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Summarize host samples and optional sequence-joined W4 guest timings."""
import argparse
import json
import math
from pathlib import Path


def summarize(values):
    ordered = sorted(values)
    if not ordered or ordered[0] < 0:
        raise ValueError("empty or nonmonotonic timing series")
    return {f"p{p}_ms": round(ordered[math.ceil(len(ordered) * p / 100) - 1] / 1e6, 4)
            for p in (50, 95, 99)}


def report(path, trace=None, samples=1000):
    rows = [json.loads(line) for line in path.read_text().splitlines()]
    if [r['sequence'] for r in rows[1:]] != list(range(1, samples + 1)):
        raise ValueError(f"expected one observation for each of {samples} injected keys")
    result = {"rfb_observed": summarize([r['rfb_ns'] for r in rows[1:]]),
              "forced_refresh_control": summarize(rows[0]['refresh_control_ns'])}
    if trace:
        frames = json.loads(trace.read_text())
        periods = {}
        for c, f in zip(frames["client"], frames["compositor"], strict=True):
            seq, received, marshalled = c
            frame, input_ms, dispatch, commit, paint, submit, retired = f
            if seq != frame:
                raise ValueError("mismatched client and compositor sequences")
            for name, interval in (
                    ("compositor_dispatch_to_client", received - dispatch),
                    ("client_draw_and_marshal", marshalled - received),
                    ("client_to_compositor_commit", commit - marshalled),
                    ("commit_to_paint", paint - commit),
                    ("compose_and_export", submit - paint),
                    ("driver_present_roundtrip", retired - submit),
                    ("compositor_dispatch_to_retired", retired - dispatch)):
                periods.setdefault(name, []).append(interval)
        result.update({name: summarize(intervals) for name, intervals in periods.items()})
        tail = json.loads(trace.with_name("input-tail.json").read_text())
        final = frames["compositor"][-len(tail):]
        result["decoded_press_to_compositor"] = summarize([
            f[2] - chain["stages"][2][0] for f, chain in zip(final, tail, strict=True)])
        result["report_to_driver_reply"] = summarize([
            f[6] - chain["stages"][0][0] for f, chain in zip(final, tail, strict=True)])
        # Count only the intersection of this report's wait with the fetching
        # thread's most recent wake-to-dispatch interval.
        wake_overlap = []
        for chain in tail:
            report_ns = chain["stages"][0][0]
            fetched_ns, _, wake, dispatched = chain["stages"][1]
            wake_overlap.append(max(0, min(fetched_ns, dispatched) - max(report_ns, wake)))
        result["input_wake_overlap"] = summarize(wake_overlap)
        for index, name in enumerate(("report_to_fetch", "fetch_to_decoded_press")):
            result[name] = summarize([r["stages"][index+1][0] - r["stages"][index][0] for r in tail])
    return result


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("samples", type=Path)
    parser.add_argument("--guest-frames", type=Path)
    parser.add_argument("--sample-count", type=int, default=1000)
    args = parser.parse_args()
    print(json.dumps(report(args.samples, args.guest_frames, args.sample_count), indent=2))
