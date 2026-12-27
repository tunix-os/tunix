// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

// Rust libc spells the C ancillary macros as functions. Use the typed
// Tunix msghdr/cmsghdr bindings checked by bindgen, including size_t lengths.
const fn cmsg_align(n: usize) -> usize {
    let mask = core::mem::size_of::<usize>() - 1;
    (n + mask) & !mask
}
pub const fn CMSG_LEN(n: u32) -> u32 {
    (cmsg_align(core::mem::size_of::<cmsghdr>()) + n as usize) as u32
}
pub const fn CMSG_SPACE(n: u32) -> u32 {
    (cmsg_align(core::mem::size_of::<cmsghdr>()) + cmsg_align(n as usize)) as u32
}
pub unsafe fn CMSG_DATA(header: *const cmsghdr) -> *mut u8 {
    unsafe { header.cast::<u8>().add(CMSG_LEN(0) as usize).cast_mut() }
}
pub unsafe fn CMSG_FIRSTHDR(msg: *const msghdr) -> *mut cmsghdr {
    let msg = unsafe { &*msg };
    if msg.msg_controllen < core::mem::size_of::<cmsghdr>() {
        return core::ptr::null_mut();
    }
    msg.msg_control.cast()
}
pub unsafe fn CMSG_NXTHDR(msg: *const msghdr, current: *const cmsghdr) -> *mut cmsghdr {
    let msg = unsafe { &*msg };
    let offset = (current as usize).wrapping_sub(msg.msg_control as usize);
    let left = msg.msg_controllen.saturating_sub(offset);
    let header = core::mem::size_of::<cmsghdr>();
    if left < header {
        return core::ptr::null_mut();
    }
    let size = unsafe { (*current).cmsg_len };
    if size < header || size > left - header || cmsg_align(size) > left - header {
        return core::ptr::null_mut();
    }
    unsafe { current.cast::<u8>().add(cmsg_align(size)).cast_mut().cast() }
}
