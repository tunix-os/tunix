// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#![no_std]
#![no_main]

extern crate alloc;

use alloc::vec::Vec;
use core::alloc::{GlobalAlloc, Layout};
use core::ffi::{c_int, c_void};
use core::ptr;

#[cfg(not(all(
    unix,
    target_os = "tunix",
    target_feature = "avx2",
    target_feature = "sha"
)))]
compile_error!("unexpected Tunix target");

unsafe extern "C" {
    fn posix_memalign(p: *mut *mut c_void, align: usize, bytes: usize) -> c_int;
    fn free(p: *mut c_void);
    fn abort() -> !;
    fn shadow_stack_status(mask: *mut u64) -> c_int;
    fn write(fd: c_int, data: *const u8, len: usize) -> isize;
}

struct Heap;

#[global_allocator]
static HEAP: Heap = Heap;

// SAFETY: posix_memalign accepts power-of-two alignments at least pointer-sized.
// All allocations in this process use the same Tunix libc.
unsafe impl GlobalAlloc for Heap {
    unsafe fn alloc(&self, layout: Layout) -> *mut u8 {
        let mut addr = ptr::null_mut();
        unsafe {
            if posix_memalign(
                &mut addr,
                layout.align().max(size_of::<usize>()),
                layout.size(),
            ) != 0
            {
                return ptr::null_mut();
            }
        }
        addr.cast()
    }

    unsafe fn dealloc(&self, addr: *mut u8, _: Layout) {
        unsafe { free(addr.cast()) }
    }
}

#[panic_handler]
fn panic(_: &core::panic::PanicInfo) -> ! {
    unsafe { abort() }
}

#[unsafe(no_mangle)]
pub extern "C" fn main() -> c_int {
    let mut mask = 0;
    let mut ssp = 0usize;
    unsafe {
        assert_eq!(shadow_stack_status(&mut mask), 0);
        core::arch::asm!("rdsspq {}", inout(reg) ssp, options(nostack, nomem));
    }
    assert_eq!(mask, 1);
    assert_ne!(ssp, 0);
    let squares: Vec<_> = (0..core::hint::black_box(1024u64)).map(|i| i * i).collect();
    assert_eq!(squares.iter().sum::<u64>(), 357389824);
    let line = b"Rust core, alloc and active shadow stack passed\n";
    assert_eq!(
        unsafe { write(1, line.as_ptr(), line.len()) },
        line.len() as isize
    );
    0
}

// alloc ships with unwind tables even for abort-only consumers. No exception
// can cross this test's C boundary. Terminate if an unwinder tries to do so.
#[unsafe(no_mangle)]
pub extern "C" fn rust_eh_personality() -> ! {
    unsafe { abort() }
}
