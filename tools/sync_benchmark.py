#!/usr/bin/env python3
"""Run the bounded KVM synchronization benchmark and retain raw samples/metadata."""
import argparse
import collections
import hashlib
import json
import os
from pathlib import Path
import platform
import statistics
import subprocess
import sys

ROOT = Path(__file__).resolve().parent.parent
QEMU = ROOT / "build/tools/qemu-build/qemu-system-x86_64"


def summarize(text):
    groups = collections.defaultdict(list)
    configuration = None
    unavailable = []
    for line in text.splitlines():
        if line.startswith("sync-bench-config "):
            configuration = {k: int(v) for k, v in
                             (item.split("=", 1) for item in line.split()[1:])}
        elif line.startswith("sync-bench-unavailable "):
            unavailable.append(line.split("=", 1)[1])
        elif line.startswith("sync-bench "):
            fields = dict(item.split("=", 1) for item in line.split()[1:])
            key = (fields.pop("mode"), fields.pop("case"), int(fields["threads"]))
            groups[key].append({k: int(v) for k, v in fields.items()})
    if not configuration or "userspace: synchronization benchmarks passed" not in text:
        raise ValueError("missing configuration or completion marker")
    results = []
    for (mode, case, threads), rows in groups.items():
        if sorted(r["sample"] for r in rows) != list(range(configuration["samples"])):
            raise ValueError(f"missing/duplicate samples for {mode}/{case}/{threads}")
        elapsed = [r["ns"] for r in rows]
        total_ops = sum(r["ops"] for r in rows)
        tails = [r["p99_ns"] for r in rows if r["latency_samples"]]
        results.append({
            "mode": mode, "case": case, "threads": threads,
            "median_ns": statistics.median(elapsed), "maximum_ns": max(elapsed),
            "median_ns_per_op": statistics.median(r["ns"] / r["ops"] for r in rows),
            "median_sampled_p99_ns": statistics.median(tails) if tails else None,
            "waits_per_op": sum(r["waits"] for r in rows) / total_ops,
            "wake_calls": sum(r["wakes"] for r in rows),
            "hardware_attempts": sum(r["hardware"] for r in rows),
            "kernel_scanned": sum(r["scanned"] for r in rows),
            "kernel_matched": sum(r["matched"] for r in rows), "samples": rows,
        })
    if not results:
        raise ValueError("no benchmark samples")
    return {"configuration": configuration, "unavailable": unavailable, "results": results}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--disk", type=Path, required=True)
    parser.add_argument("--output", type=Path, default=ROOT / "build/sync-benchmark/results")
    parser.add_argument("--cpus", type=int, default=4)
    parser.add_argument("--cpu", default="host,migratable=off")
    parser.add_argument("--cpu-pm", action="store_true")
    parser.add_argument("--timeout", type=int, default=240)
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=True)
    (args.output / "results.json").unlink(missing_ok=True)
    command = [sys.executable, str(ROOT / "tools/smoke.py"), "--disk", str(args.disk),
               "--accel", "kvm", "--cpu", args.cpu, "--cpus", str(args.cpus),
               "--timeout", str(args.timeout), "--expect",
               "userspace: synchronization benchmarks passed"]
    if args.cpu_pm:
        command.append("--cpu-pm")
    result = subprocess.run(command, text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    (args.output / "serial.log").write_text(result.stdout)
    if result.returncode:
        print(result.stdout)
        return result.returncode
    data = summarize(result.stdout)
    data["environment"] = {
        "host": platform.platform(), "allowed_host_cpus": sorted(os.sched_getaffinity(0)),
        "host_cpuinfo": Path("/proc/cpuinfo").read_text().split("\n\n", 1)[0],
        "qemu_sha256": hashlib.sha256(QEMU.read_bytes()).hexdigest(),
        "disk_sha256": hashlib.sha256(args.disk.read_bytes()).hexdigest(),
        "qemu_revision": subprocess.check_output(
            ["git", "-C", str(ROOT / "qemu"), "rev-parse", "HEAD"], text=True).strip(),
        "qemu_diff": subprocess.check_output(
            ["git", "-C", str(ROOT / "qemu"), "diff"], text=True),
        "qemu": subprocess.check_output([str(QEMU), "--version"], text=True).splitlines()[0],
        "command": command, "note": "Virtualized hardware timing; scheduler policy unchanged.",
    }
    (args.output / "results.json").write_text(json.dumps(data, indent=2) + "\n")
    print("mode     workload           threads  median ns/op  sampled p99 ns  futex waits/op")
    for r in data["results"]:
        tail = (f'{r["median_sampled_p99_ns"]:.0f}'
                if r["median_sampled_p99_ns"] is not None else "unavailable")
        print(f'{r["mode"]:8} {r["case"]:18} {r["threads"]:7} '
              f'{r["median_ns_per_op"]:13.2f} {tail:>15} '
              f'{r["waits_per_op"]:15.4f}')
    print("Unavailable backends:", ", ".join(data["unavailable"]) or "none")
    print("Raw samples and host metadata:", args.output)
    return 0


if __name__ == "__main__":
    sys.exit(main())
