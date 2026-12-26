// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

//! Native Tunix process and service primitives. Handles close on drop and
//! on exec. Passing a handle to another process delegates its current rights.
//! A successful rights check says nothing about subsequent peer liveness.

use std::ffi::CStr;
use std::io;
use std::os::fd::{AsFd, AsRawFd, BorrowedFd, FromRawFd, OwnedFd};
pub use tunix_sys as sys;

fn status(value: i32) -> io::Result<i32> {
    if value < 0 {
        Err(io::Error::last_os_error())
    } else {
        Ok(value)
    }
}

/// The caller passes a newly returned native descriptor or a negative error.
unsafe fn take(fd: i32) -> io::Result<OwnedFd> {
    Ok(unsafe { OwnedFd::from_raw_fd(status(fd)?) })
}

/// Snapshot descriptor rights. Duplicates can have different rights.
pub fn rights(fd: impl AsFd) -> io::Result<u64> {
    let mut value = 0;
    status(unsafe { sys::tunix_fd_rights_get(fd.as_fd().as_raw_fd(), &mut value) })?;
    Ok(value)
}

/// Retain only the requested rights. Cannot revoke a duplicate or a live mapping.
pub fn limit_rights(fd: impl AsFd, rights: u64) -> io::Result<()> {
    status(unsafe { sys::tunix_fd_rights_limit(fd.as_fd().as_raw_fd(), rights) })?;
    Ok(())
}

/// Enter irreversible capability mode for this process after opening resources.
pub fn enter_capability_mode() -> io::Result<()> {
    status(unsafe { sys::tunix_cap_enter() })?;
    Ok(())
}

/// Whether ambient access is restricted for the calling process.
pub fn in_capability_mode() -> io::Result<bool> {
    let mut mode = 0;
    status(unsafe { sys::tunix_cap_getmode(&mut mode) })?;
    Ok(mode != 0)
}

macro_rules! handle {
    ($(#[$attr:meta])* $name:ident) => {
        $(#[$attr])*
        #[derive(Debug)]
        pub struct $name(OwnedFd);

        impl AsFd for $name {
            fn as_fd(&self) -> BorrowedFd<'_> { self.0.as_fd() }
        }

        impl From<$name> for OwnedFd {
            fn from(value: $name) -> Self { value.0 }
        }
    };
}

handle!(
    /// A bidirectional native record transport, suitable for control traffic.
    Channel
);

impl Channel {
    /// Create two connected endpoints with close-on-exec set atomically.
    pub fn pair(nonblocking: bool) -> io::Result<(Self, Self)> {
        let mut pair = [-1; 2];
        let flags = libc::O_CLOEXEC | if nonblocking { libc::O_NONBLOCK } else { 0 };
        status(unsafe { sys::tunix_channel_pair(pair.as_mut_ptr(), flags) })?;
        // SAFETY: on success the kernel installed two distinct descriptors.
        Ok(unsafe {
            (
                Self(OwnedFd::from_raw_fd(pair[0])),
                Self(OwnedFd::from_raw_fd(pair[1])),
            )
        })
    }

    /// Submit one complete record. Never retry an ambiguous send.
    pub fn send(&self, record: &[u8]) -> io::Result<()> {
        let len = unsafe { libc::write(self.0.as_raw_fd(), record.as_ptr().cast(), record.len()) };
        if len < 0 {
            return Err(io::Error::last_os_error());
        }
        if len as usize != record.len() {
            return Err(io::ErrorKind::WriteZero.into());
        }
        Ok(())
    }

    /// Read a record. EMSGSIZE leaves the entire record available for retry.
    pub fn receive(&self, out: &mut [u8]) -> io::Result<usize> {
        let len = unsafe { libc::read(self.0.as_raw_fd(), out.as_mut_ptr().cast(), out.len()) };
        if len < 0 {
            Err(io::Error::last_os_error())
        } else {
            Ok(len as usize)
        }
    }
}

handle!(
    /// Private service namespace. Identical names in other scopes are unrelated.
    Scope
);

handle!(
    /// A published record service. Dropping the last listener ends discovery.
    Listener
);

impl Scope {
    /// Create a new private scope with lookup and publication authority.
    pub fn new() -> io::Result<Self> {
        unsafe { take(sys::tunix_service_scope(libc::O_CLOEXEC)).map(Self) }
    }

    /// Adopt a delegated descriptor. The kernel checks its type and rights on use.
    pub fn from_descriptor(fd: OwnedFd) -> Self {
        Self(fd)
    }

    /// Publish a sequenced-packet listener with a positive requested backlog.
    pub fn listen(&self, name: &CStr, backlog: u32) -> io::Result<Listener> {
        let ty = libc::SOCK_SEQPACKET | libc::SOCK_CLOEXEC;
        unsafe {
            take(sys::tunix_service_listen(
                self.0.as_raw_fd(),
                name.as_ptr(),
                ty,
                backlog,
            ))
            .map(Listener)
        }
    }

    /// Connect to a named service in this scope. The service chooses its transport.
    pub fn connect(&self, name: &CStr) -> io::Result<OwnedFd> {
        unsafe {
            take(sys::tunix_service_connect(
                self.0.as_raw_fd(),
                name.as_ptr(),
                libc::SOCK_CLOEXEC,
            ))
        }
    }
}

impl Listener {
    /// Accept an independently owned connection.
    pub fn accept(&self) -> io::Result<OwnedFd> {
        unsafe {
            take(sys::tunix_service_accept(
                self.0.as_raw_fd(),
                libc::SOCK_CLOEXEC,
            ))
        }
    }
}

handle!(
    /// Shared backing. Mapping it requires a separate synchronization and
    /// lifetime contract, so this type never hands out safe aliased slices.
    SharedMemory
);

impl SharedMemory {
    /// Create non-executable shared storage of a page-aligned size in bytes.
    pub fn new(bytes: usize) -> io::Result<Self> {
        unsafe { take(sys::tunix_shm_create(bytes, libc::O_CLOEXEC)).map(Self) }
    }

    /// Add irreversible seals. Existing mappings may prevent an exclusive seal.
    pub fn seal(&self, seals: u32) -> io::Result<()> {
        status(unsafe { sys::tunix_shm_add_seals(self.0.as_raw_fd(), seals) })?;
        Ok(())
    }

    /// Snapshot the shared object's current seals.
    pub fn seals(&self) -> io::Result<u32> {
        status(unsafe { sys::tunix_shm_get_seals(self.0.as_raw_fd()) }).map(|s| s as u32)
    }
}
