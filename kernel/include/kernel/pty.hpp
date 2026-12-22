// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/terminal.hpp>
#include <tunix/terminal_service.h>

namespace kernel::terminal::pty {
/** Kernel PTY endpoints. Line editing and byte queues belong to terminal-srv.
 * A file pins one nonrecycled pair; namespace names never retarget old files.
 * @see [Pseudo-terminals](pty.md) */
extern const vfs::Operations master_operations;
extern const vfs::Operations slave_operations;
/// Boot-only publication of the devpts backing under devfs.
bool initialize(const vfs::Path& covered);
/// Signed current provider only. Each slab is prepared before its first CREATE.
long register_provider(user::Process&);
bool provider_ready();
/// Number of retained pairs, including quarantined and unlinked pairs.
size_t retained_pairs();
bool matches(const vfs::File&);
Instance* endpoint(const vfs::File&);
bool master(const vfs::File&);
long open_alias(vfs::File&, unsigned, Instance&);
/// Caller atomically pins source File + outer rights, including PTY_PEER/IOCTL.
long open_peer(vfs::File&, unsigned flags, uint64_t rights);
bool eligible(const vfs::File&);
user::Space* pin_owner(vfs::File&, uint64_t&);
/// Serialize final shared admission with master close under this pair's state lock.
bool activate(vfs::File&, uint64_t, uint32_t*);
/// Stamp immutable endpoint/side metadata for trusted worker attachment.
void address(const vfs::File&, tunix_terminal_message&);
long call(Instance&, tunix_terminal_message&);
/// Explicit provider notification; do not deduplicate against stale kernel samples.
void publish(const tunix_terminal_message&);
/// Close only the retired incarnation; release uncertain retirement quarantines.
void provider_lost(uint64_t incarnation);
void signal(uint64_t identity, int signo);
void reset(Instance&);
void changed(Instance&);
}
