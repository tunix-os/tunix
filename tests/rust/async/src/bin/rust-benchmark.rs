// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

//! Identical workloads on the Linux host and the Tunix guest. Verify useful
//! work before reporting timings. Exclude test data generation and one warmup.
use rayon::prelude::*;
use std::env;
use std::fs;
use std::hint::black_box;
use std::process::Command;
use std::sync::{Condvar, Mutex};
use std::thread;
use std::time::Instant;

fn samples(case: &str, jobs: usize, units: usize, mut run: impl FnMut()) {
    run();
    for sample in 1..=7 {
        let start = Instant::now();
        run();
        let ns = start.elapsed().as_nanos();
        println!("rust timing {case} jobs={jobs} sample={sample} units={units} ns={ns}");
    }
}

fn compute(start: usize, end: usize) -> u64 {
    // Fixed-size CPU workload. Each lane is independent, enabling auto-vectorization.
    (start..end)
        .map(|i| {
            let x = (i as u64).wrapping_mul(0x5851_f42d_4c95_7f2d);
            x.rotate_left(17).wrapping_add(x >> 8) ^ i as u64
        })
        .fold(0, u64::wrapping_add)
}

fn handoff(rounds: usize) {
    let state = (Mutex::new(false), Condvar::new());
    thread::scope(|s| {
        let exchange = |expected| {
            for _ in 0..rounds {
                let mut ready = state
                    .1
                    .wait_while(state.0.lock().unwrap(), |value| *value != expected)
                    .unwrap();
                *ready = !expected;
                drop(ready);
                state.1.notify_one();
            }
        };
        s.spawn(move || exchange(true));
        exchange(false);
    });
}

fn main() {
    if env::args().nth(1).as_deref() == Some("--child") {
        return;
    }
    #[cfg(target_os = "tunix")]
    {
        unsafe extern "C" {
            fn tunix_sync_usable_waits() -> u64;
        }
        assert_ne!(
            unsafe { tunix_sync_usable_waits() },
            0,
            "unqualified wait backend"
        );
    }
    let n = thread::available_parallelism().unwrap().get();
    assert_eq!(
        n,
        env::var("TUNIX_BUILD_JOBS")
            .unwrap()
            .parse::<usize>()
            .unwrap()
    );
    let rg = env::args_os().nth(1).expect("ripgrep executable");
    let rows = 1 << 25;
    let checksum = compute(0, black_box(rows));
    let mut workers = vec![1, n];
    workers.dedup();
    for &jobs in &workers {
        samples("compute", jobs, rows, || {
            let result = thread::scope(|s| {
                let parts: Vec<_> = (0..jobs)
                    .map(|i| s.spawn(move || compute(rows * i / jobs, rows * (i + 1) / jobs)))
                    .collect();
                parts
                    .into_iter()
                    .map(|p| p.join().unwrap())
                    .fold(0u64, u64::wrapping_add)
            });
            assert_eq!(black_box(result), checksum);
        });
    }
    // Separate creation/teardown cost from steady-state parallel work. A
    // dedicated pool is dropped before timing fork/exec or external programs.
    for &jobs in &workers {
        samples("threads", jobs, jobs, || {
            thread::scope(|scope| {
                for _ in 0..jobs {
                    scope.spawn(|| ());
                }
            });
        });
        let pool = rayon::ThreadPoolBuilder::new()
            .num_threads(jobs)
            .build()
            .unwrap();
        samples("rayon", jobs, rows, || {
            let result = pool.install(|| {
                (0..jobs)
                    .into_par_iter()
                    .map(|i| compute(rows * i / jobs, rows * (i + 1) / jobs))
                    .reduce(|| 0, u64::wrapping_add)
            });
            assert_eq!(black_box(result), checksum);
        });
    }
    let mutex = Mutex::new(0u64);
    let count = 1_000_000;
    samples("mutex", 1, count, || {
        for _ in 0..count {
            *mutex.lock().unwrap() += 1;
        }
    });
    assert_eq!(*mutex.lock().unwrap(), 8 * count as u64);
    samples("condvar", 2, 4000, || handoff(4000));
    let exe = env::current_exe().unwrap();
    samples("spawn", 1, 24, || {
        for _ in 0..24 {
            assert!(
                Command::new(&exe)
                    .arg("--child")
                    .status()
                    .unwrap()
                    .success()
            );
        }
    });
    // Warm-cache, data-dependent search. Require one match in every file so
    // a skipped subtree or partial scan cannot be mistaken for a speedup.
    fs::create_dir("corpus").unwrap();
    let mut data = b"pub fn load(id: usize) -> usize { id + 1 }\n".repeat(4096);
    data.extend_from_slice(b"const RESULT_517: u64 = 29;\n");
    let files = 256;
    for i in 0..files {
        fs::write(format!("corpus/{i}.rs"), &data).unwrap();
    }
    for &jobs in &workers {
        for (case, mode) in [("read", "--no-mmap"), ("mmap", "--mmap")] {
            samples(case, jobs, files * data.len(), || {
                let output = Command::new(&rg)
                    .args([
                        mode,
                        "-j",
                        &jobs.to_string(),
                        "--no-config",
                        "--no-ignore",
                        "-c",
                        r"^const RESULT_[0-9]+:",
                        "corpus",
                    ])
                    .output()
                    .unwrap();
                assert!(
                    output.status.success(),
                    "{}",
                    String::from_utf8_lossy(&output.stderr)
                );
                let stdout = std::str::from_utf8(&output.stdout).unwrap();
                assert_eq!(stdout.lines().count(), files);
                assert!(stdout.lines().all(|line| line.ends_with(":1")));
            });
        }
    }
    fs::remove_dir_all("corpus").unwrap();
}
