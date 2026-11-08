# Diagnostic-profile disk logging integration

Native NVMe, writable ext2 roots and the bounded userspace log collector are
implemented and [qualified on the N100](n100-hardware.md). The installed-root
profile enables `LOG_DISK=1`; see [file-backed capture](kernel-log.md#file-backed-diagnostic-capture).
These are no longer storage bring-up prerequisites.

The optional remaining extension is integrating that collector into the separate,
noninteractive [UEFI diagnostic profile](diagnostic-uefi.md). That profile currently
disables storage startup and relies on its RAM log and framebuffer replay.

If added, use the existing block/filesystem and collector interfaces with an
explicitly selected writable destination. Preserve the storage-free profile for
early bring-up; report destination admission, log completion and errors on screen.
Do not infer a write destination from partition order or silently use the Linux
EFI System Partition. Qualification must cover bounded output, synchronization,
clean shutdown and independent Linux readback.

Failures before storage becomes usable still require framebuffer capture. The
N100/Linkr setup has no usable UART channel. Disk logging supplements the retained
RAM log and screen diagnostics; it cannot replace them.
