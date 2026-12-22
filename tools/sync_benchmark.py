#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Run the bounded KVM synchronization benchmark and retain raw samples/metadata."""
import argparse
import collections
import hashlib
import json
import os
from pathlib import Path
import platform
import resource
import re
import statistics
import subprocess
import sys

ROOT = Path(__file__).resolve().parent.parent
QEMU = ROOT / "build/tools/qemu-build/qemu-system-x86_64"


def summarize(text, required):
    groups = collections.defaultdict(list)
    configuration = None
    runtime = collections.defaultdict(list)
    for line in text.splitlines():
        if line.startswith("sync-bench-config "):
            configuration = {k: int(v) for k, v in
                             (item.split("=", 1) for item in line.split()[1:])}
        elif line.startswith("runtime-bench "):
            fields = dict(item.split("=", 1) for item in line.split()[1:])
            runtime[fields.pop("case")].append({k: int(v) for k, v in fields.items()})
        elif line.startswith("sync-bench "):
            fields = dict(item.split("=", 1) for item in line.split()[1:])
            key = (fields.pop("mode"), fields.pop("case"), int(fields["threads"]))
            groups[key].append({k: int(v) for k, v in fields.items()})
    bit = {'mwaitx': 1, 'waitpkg': 2}[required]
    if (not configuration or configuration["cpus"] < 2 or not configuration["tsc_hz"]
            or not configuration["usable"] & bit
            or "userspace: synchronization benchmarks passed" not in text):
        raise ValueError("missing native wait qualification or completion marker")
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
            "median_ops_per_second": statistics.median(r["ops"] * 1e9 / r["ns"] for r in rows),
            "median_sampled_p99_ns": statistics.median(tails) if tails else None,
            "waits_per_op": sum(r["waits"] for r in rows) / total_ops,
            "scheduled_ns_per_op": sum(r["scheduled_ns"] for r in rows) / total_ops,
            "dispatches_per_op": sum(r["dispatches"] for r in rows) / total_ops,
            "parks_per_op": sum(r["parks"] for r in rows) / total_ops,
            "wake_calls": sum(r["wakes"] for r in rows),
            "hardware_attempts": sum(r["hardware"] for r in rows),
            "kernel_scanned": sum(r["scanned"] for r in rows),
            "kernel_matched": sum(r["matched"] for r in rows), "samples": rows,
        })
    if ({result["mode"] for result in results} != {"auto", required}
            or not any(result["mode"] == required and result["hardware_attempts"] for result in results)):
        raise ValueError("missing native wait samples or unexpected benchmark mode")
    lifecycle = []
    for case, rows in runtime.items():
        if sorted(r["sample"] for r in rows) != list(range(configuration["samples"])):
            raise ValueError(f"missing/duplicate runtime samples for {case}")
        lifecycle.append({"case": case, "samples": rows,
                          "median_ns_per_op": statistics.median(r["ns"] / r["ops"] for r in rows),
                          "median_reclaim_ns": statistics.median(r["reclaim_ns"] for r in rows)})
    if len(lifecycle) != 4:
        raise ValueError("missing lifecycle/TLS benchmark coverage")
    return {"configuration": configuration, "results": results,
            "runtime_results": lifecycle}


def main():
    from qemu_platform import native_wait_profile

    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--disk", type=Path, required=True)
    parser.add_argument("--output", type=Path, default=ROOT / "build/sync-benchmark/results")
    parser.add_argument("--cpus", type=int, default=2)
    parser.add_argument("--cpu", default="host,migratable=off")
    parser.add_argument("--vcpu-cpus", help="ordered host CPU list, one core per vCPU")
    parser.add_argument("--helper-cpus", help="separate host CPUs for QEMU helper threads")
    parser.add_argument("--require-backend", choices=("mwaitx", "waitpkg"),
                        help="stop and fail if the requested backend does not qualify")
    parser.add_argument("--timeout", type=int, default=240)
    args = parser.parse_args()
    args.require_backend = native_wait_profile(args.require_backend)
    if (args.vcpu_cpus is None) != (args.helper_cpus is None):
        parser.error("pinning requires both --vcpu-cpus and --helper-cpus")
    args.output.mkdir(parents=True, exist_ok=True)
    (args.output / "results.json").unlink(missing_ok=True)
    command = [sys.executable, str(ROOT / "tools/smoke.py"), "--disk", str(args.disk),
               "--accel", "kvm", "--cpu", args.cpu, "--cpus", str(args.cpus),
               "--native-wait", args.require_backend,
               "--timeout", str(args.timeout), "--expect",
               "userspace: synchronization benchmarks passed", "--expect-any", "sync-bench: FAILED"]
    affinity_path = args.output / "affinity.json"
    if args.vcpu_cpus is not None:
        command += ["--vcpu-cpus", args.vcpu_cpus, "--helper-cpus", args.helper_cpus,
                    "--affinity-report", str(affinity_path),
                    "--pin-checkpoint", "sync-bench: placement checkpoint",
                    "--pin-measurement-start", "sync-bench-config"]
    usage_before = resource.getrusage(resource.RUSAGE_CHILDREN)
    result = subprocess.run(command, text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    (args.output / "serial.log").write_text(result.stdout)
    if result.returncode:
        print(result.stdout)
        return result.returncode
    data = summarize(result.stdout, args.require_backend)
    usage_after = resource.getrusage(resource.RUSAGE_CHILDREN)
    xstate = re.search(r"xstate: save=(\S+) bytes=(\d+) mask=(0x[0-9a-fA-F]+)", result.stdout)
    from build_profile import capture
    data["environment"] = {
        "build_profile": capture(args.disk),
        "xstate": ({"backend": xstate[1], "bytes": int(xstate[2]), "mask": xstate[3]}
                   if xstate else None),
        "host_child_cpu_seconds": (usage_after.ru_utime + usage_after.ru_stime -
                                   usage_before.ru_utime - usage_before.ru_stime),
        "host": platform.platform(), "allowed_host_cpus": sorted(os.sched_getaffinity(0)),
        "affinity": (json.loads(affinity_path.read_text())
                     if args.vcpu_cpus is not None else None),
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
    for row in data["runtime_results"]:
        print(f'{row["case"]}: {row["median_ns_per_op"]:.2f} ns/op; '
              f'reclamation observation {row["median_reclaim_ns"]:.0f} ns')
    print("Raw samples and host metadata:", args.output)
    return 0


if __name__ == "__main__":
    sys.exit(main())
