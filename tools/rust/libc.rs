// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

// Bindgen emits const size, alignment and offset checks below. Handwritten
// views flatten the C unions that Rust's Unix crate API exposes as fields.
// tests/rust/abi.c verifies these views independently using the target GCC.
#![allow(
    missing_debug_implementations,
    missing_copy_implementations,
    unused_imports
)]
use core::ffi::{c_int, c_void};
use core::prelude::rust_2021::*;

pub type size_t = usize;
pub type ssize_t = isize;
pub type uintptr_t = usize;
pub type intptr_t = isize;
pub type ptrdiff_t = isize;
pub type sighandler_t = usize;
pub type winsize = tunix_winsize;
pub const RTLD_DEFAULT: *mut c_void = core::ptr::null_mut();
pub const RTLD_NEXT: *mut c_void = usize::MAX as *mut c_void;
pub const SIG_DFL: sighandler_t = 0;
pub const SIG_IGN: sighandler_t = 1;
pub const SIG_ERR: sighandler_t = usize::MAX;
pub const MAP_FAILED: *mut c_void = usize::MAX as *mut c_void;
pub const RLIM_INFINITY: rlim_t = rlim_t::MAX;
pub const PTHREAD_MUTEX_INITIALIZER: pthread_mutex_t = pthread_mutex_t { __opaque: [0; 4] };
pub const PTHREAD_COND_INITIALIZER: pthread_cond_t = pthread_cond_t { __opaque: [0; 8] };
pub const PTHREAD_RWLOCK_INITIALIZER: pthread_rwlock_t = pthread_rwlock_t { __opaque: [0; 8] };

#[repr(C)]
#[derive(Copy, Clone, Debug)]
pub struct sigaction {
    pub sa_sigaction: sighandler_t,
    pub sa_mask: sigset_t,
    pub sa_flags: c_int,
}

impl siginfo_t {
    pub unsafe fn si_addr(&self) -> *mut c_void {
        self.__bindgen_anon_1.si_addr
    }
}

#[repr(C, align(4))]
#[derive(Copy, Clone, Debug, Eq, PartialEq, Hash)]
pub struct in6_addr {
    pub s6_addr: [u8; 16],
}

#[repr(C)]
#[derive(Copy, Clone, Debug)]
pub struct epoll_event {
    pub events: u32,
    pub u64: u64,
}

unsafe extern "C" {
    pub fn atexit(callback: extern "C" fn()) -> c_int;
    pub fn signal(sig: c_int, handler: sighandler_t) -> sighandler_t;
    pub fn pthread_create(
        thread: *mut pthread_t,
        attrs: *const pthread_attr_t,
        start: extern "C" fn(*mut c_void) -> *mut c_void,
        arg: *mut c_void,
    ) -> c_int;
}

pub const fn WIFEXITED(s: c_int) -> bool {
    s & 127 == 0
}
pub const fn WEXITSTATUS(s: c_int) -> c_int {
    (s >> 8) & 255
}
pub const fn WIFSIGNALED(s: c_int) -> bool {
    s & 127 != 0 && s & 127 != 127
}
pub const fn WTERMSIG(s: c_int) -> c_int {
    s & 127
}
pub const fn WIFSTOPPED(s: c_int) -> bool {
    s & 255 == 127
}
pub const fn WSTOPSIG(s: c_int) -> c_int {
    WEXITSTATUS(s)
}
pub const fn WIFCONTINUED(s: c_int) -> bool {
    s == 0xffff
}
pub const fn WCOREDUMP(s: c_int) -> bool {
    s & 128 != 0
}

// sys/sysmacros.h encodes each part in a 32-bit half.
pub const fn makedev(maj: u32, min: u32) -> dev_t {
    ((maj as u64) << 32) | min as u64
}
pub const fn major(dev: dev_t) -> u32 {
    (dev >> 32) as u32
}
pub const fn minor(dev: dev_t) -> u32 {
    dev as u32
}
