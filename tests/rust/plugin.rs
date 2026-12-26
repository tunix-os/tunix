// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

//! A separate Rust cdylib, with no executable-provided Rust ABI symbols.
//! This exercises dynamic TLS initialization in a pre-existing thread.
use std::cell::Cell;

thread_local! { static CALLS: Cell<usize> = const { Cell::new(0) }; }

#[unsafe(no_mangle)]
pub extern "C" fn next_call() -> usize {
    CALLS.with(|counter| {
        let n = counter.get() + 1;
        counter.set(n);
        n
    })
}
