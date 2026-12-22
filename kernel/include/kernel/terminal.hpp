// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/vfs.hpp>
#include <kernel/terminal_control.hpp>

namespace kernel::terminal {
/** One terminal's session authority and sleepable data/control admission.
 * File pins and controlling-session associations retain the provider owner.
 * Retain callbacks are atomic/nonblocking; release runs outside leaf locks. */
struct Instance {
    user::TerminalAuthority authority; ///< Relationship-lock protected session/foreground state.
    thread::RwLock gate{}; ///< Mediated data admits shared; authority transitions exclude it.
    void* owner = nullptr; ///< Stable backend object; console has boot lifetime.
    void (*retain_owner)(void*) = nullptr;
    void (*release_owner)(void*) = nullptr;
    SpinLock metadata_lock{}; ///< Physical devfs ownership, independent of session/FD authority.
    uint32_t inode_uid = 0, inode_gid = 0, inode_mode = 0600;
    unsigned physical_index = UINT32_MAX; ///< Physical identity only.
    uint64_t open_epoch = 1; ///< Retires descriptions only on hangup, not foreground changes.
};

/** Boot-lifetime physical VT. User-visible descriptions remain revocable;
 * these kernel objects are never freed or retargeted on logout. */
void initialize_consoles(); ///< Before devfs publication.
Instance& console(unsigned index = 0);
bool physical(const Instance&);
unsigned console_index(const Instance&);
uint64_t wire(const Instance&);
Instance& instance(const vfs::File&);
Instance& instance(user::TerminalAuthority&);
void metadata(Instance&, tunix_stat&);
long open_description(vfs::File&, Instance&, unsigned flags, const security::Credentials&,
                      bool alias = false);
void close_description(vfs::File&);
void bootstrap_description(vfs::File&); // Kernel-created console sinks only; never a user ioctl.
uint64_t description_epoch(const vfs::File&);
bool description_live(const vfs::File&);
void retire_description_epoch(Instance&); // Caller holds this endpoint's Transition.
void retain(Instance&);
void release(Instance&);

// Common mapping-enrollment gate precedes each endpoint gate. Ordinary data
// admission uses only the endpoint gate; lifecycle and membership edits take
// both gates before withdrawing affected bindings or changing authority.
void lock_authority();
void unlock_authority();

/** Retained endpoint policy edit. Lock order: common enrollment gate, then
 * endpoint gate. Destruction drops the owner pin after releasing both gates. */
class Transition {
public:
    /// Membership changes select the caller's controlling endpoint under admission.
    explicit Transition(bool withdraw = true);
    explicit Transition(Instance&, bool withdraw = true);
    ~Transition();
    Transition(const Transition&) = delete;
    Transition& operator=(const Transition&) = delete;

private:
    Instance* instance_ = nullptr;
    void enter(bool withdraw);
};

bool direct_allowed();
bool direct_allowed(Instance&);
void hangup();
void hangup(Instance&);
void signal_foreground(int, unsigned index = 0);
long open_alias();
void opened(Instance&,
            unsigned flags); // Only after successful physical terminal descriptor publication.
void lost_input();           // Discard an unfinished line after keyboard queue overflow.
unsigned readiness(Instance&);
ipc::PollSource* poll_source(Instance&);
long read(Instance&, vfs::Transfer& transfer, size_t bytes, bool nonblocking, uint64_t epoch = 0);
long write(Instance&, vfs::Transfer& transfer, size_t bytes, uint64_t epoch = 0);
long ioctl(Instance&, uint64_t command, vfs::Transfer&, uint64_t argument, bool master = false,
           uint64_t epoch = 0);
long ioctl(uint64_t command, vfs::Transfer& transfer, uint64_t argument, uint64_t epoch = 0);
}
