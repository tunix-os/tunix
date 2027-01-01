// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/poll.hpp>
#include <tunix/login.h>
#include <tunix/network_service.h>
#include <kernel/service_device_identity.hpp>
#include <kernel/vfs.hpp>

namespace kernel::user {
struct Process;
struct SharedObject;
struct Space;
}

namespace kernel::ipc {
/// Acquire or consume one login-, requester- and output-bound sharing grant.
long capture_control(user::Process&, int descriptor, uintptr_t source, bool deliver);
struct PosixQueueNotification;
extern const vfs::Operations fifo_operations;
long pipe_capacity(vfs::File&, bool resize, uint64_t bytes, bool privileged);
long posix_queue_open(uintptr_t name, unsigned flags, unsigned mode, uintptr_t attributes);
long posix_queue_unlink(uintptr_t name);
long posix_queue_attributes(int fd, uintptr_t input, uintptr_t output);
long posix_queue_notify(int fd, uintptr_t event);
long posix_queue_close(int fd);
void retire_posix_queue_notifications(user::Process&);
long posix_queue_transfer(int fd, uintptr_t address, size_t bytes, uintptr_t priority,
                          uintptr_t timeout, bool send, bool realtime);
long sysv_memory_get(int key, size_t bytes, unsigned flags);
long sysv_memory_attach(int id, uintptr_t address, unsigned flags);
long sysv_memory_control(int id, int command, uintptr_t address);
long message_get(int key, unsigned flags);
long message_control(int id, int command, uintptr_t address);
long message_send(int id, uintptr_t address, size_t bytes, unsigned flags);
long message_receive(int id, uintptr_t address, size_t bytes, int64_t type, unsigned flags);
long semaphore_get(int key, int count, unsigned flags);
long semaphore_control(int id, unsigned number, int command, uintptr_t argument);
/// Apply one entire operation vector or wait until the monotonic deadline in ns.
/// UINT64_MAX waits indefinitely. Timeout leaves values and SEM_UNDO unchanged.
long semaphore_operate(int id, uintptr_t operations, size_t count, uint64_t deadline = UINT64_MAX);
void semaphore_exit(user::Process& process);

/** Charge actual local IPC backing against a share of managed RAM. Separate
 * instances isolate the pathname and native copied-transport pools. */
class SocketMemoryBudget {
public:
    static size_t limit();
    bool charge(size_t bytes);
    void uncharge(size_t bytes);

private:
    size_t charged_ = 0;
};

/// Shared byte budget for pathname sockets and dynamically allocated socket control records.
extern SocketMemoryBudget local_socket_accounting;

/// Linux SCM_MAX_FD, shared across all SCM_RIGHTS headers in one message.
inline constexpr unsigned socket_max_rights = 253;

/** Owning descriptor list, allocated to the exact submitted count. A copied
 * byte queue also uses next and position to attach it to its first byte.
 * Zero descriptors can mark a credential change between two queued writes.
 * Only the kernel supplies the sender, never a caller's control payload. */
struct SocketRights {
    SocketRights* next = nullptr;
    SocketRights* graph_next = nullptr; ///< Independent membership in one receiving endpoint.
    SocketRights** graph_link = nullptr;
    unsigned position = 0;
    unsigned count = 0;
    unsigned capacity;
    bool nested = false; ///< At least one retained endpoint can itself hold descriptors.
    tunix_ucred sender{};

    vfs::Descriptor* descriptors() {
        return reinterpret_cast<vfs::Descriptor*>(this + 1);
    }

    size_t allocation() const {
        return sizeof(*this) + capacity * sizeof(vfs::Descriptor);
    }
};

/// Drops owners outside transport locks, including chains retired by close.
void release_socket_rights(SocketRights*);

/** Size descriptor reservations before installing anything. A credential
 * record takes precedence over rights. The payload and control are reserved
 * across checked copyout so EFAULT leaves both available for a retry. */
struct ReceivedControl {
    const tunix_ucred* sender;
    size_t capacity;
    unsigned offered, wanted;
    bool include_sender;

    ReceivedControl(size_t capacity, const tunix_ucred*, const SocketRights*);
    bool copy(user::Space&, tunix_msghdr&, const int* fds, unsigned installed) const;
};

/** Returns two owning endpoint references. The caller publishes or drops both.
 * A supplied budget funds the pair and its payload for the pair's lifetime. */
long create_transport(unsigned flags, TransportKind kind, vfs::File* (&files)[2],
                      SocketMemoryBudget* = nullptr, bool anonymous_pair = false);
/// Intrusive link owned by a native listener until an unpublished endpoint is accepted.
vfs::File*& transport_pending_link(vfs::File&);
unsigned listen_backlog(unsigned requested);
unsigned socket_send_buffer(int requested);
unsigned socket_receive_buffer(int requested);
unsigned transport_send_buffer(vfs::File&);
void set_transport_send_buffer(vfs::File&, unsigned bytes, bool unpublished = false);
/// Serialize an incoming SO_PASSCRED transition with the next accepted byte.
/// Caller owns the pathname socket lock. No allocation or sleeping.
void set_transport_passcred(vfs::File&, bool enabled);
void set_peer(vfs::File& unpublished, const tunix_ucred& peer);
/// Borrow the immutable peer snapshot while owning the transport file.
const tunix_ucred& transport_peer(const vfs::File&);
const tunix_login_peer& transport_login_peer(const vfs::File&);
/// Private connection handles remain pinned by the public socket wrapper.
long transfer_socket(vfs::File&, vfs::Transfer&, size_t, unsigned flags, bool send);
long message_socket(vfs::File&, uintptr_t header, unsigned flags, bool send, uint64_t outer_rights);
void shutdown_socket(vfs::File&, int how, bool drain);
/// Adopt the exact rights list on success. The caller starts with a null result.
/// Only anonymous pair channels may reserve references to other pairs.
long collect_socket_rights(user::Process&, uintptr_t control, size_t bytes, SocketRights*& result,
                           const vfs::File* channel = nullptr);
long nic_buffer_map(int, bool, uint64_t&, uint64_t&, uint32_t&);
long network_delegate(uintptr_t);
long nic_queue_control(unsigned, uintptr_t);
void nic_queues_retire(user::Process&);
long service_peer(int descriptor, tunix_service_peer&);
void set_login_peer(vfs::File& unpublished, const tunix_login_peer&);
void set_service_peer(vfs::File& unpublished, const tunix_service_peer& peer,
                      uint64_t display_grant = 0);
// Before publication only. Server endpoints of a controlled service cannot
// survive exec; service transports prohibit descriptor transfer.
uint64_t account_incarnation();
/// Pin the current signed account provider. Returns a lookup-only FD or negative errno.
long install_account_directory(vfs::Files&, bool cloexec);
/// Validate a storage broker directory in the caller's table and retain lookup only.
long retain_storage_directory(vfs::Files&, int source);
/// Anonymous streams, packet pairs, and private connection scopes can be
/// handed to a new process directly. Only pairs participate in the SCM_RIGHTS graph.
bool worker_transport(const vfs::File&);
bool worker_scope(const vfs::File&);

/// Allow a byte pipe for stdio, or an anonymous packet pair for the PTY relay.
bool account_transport(const vfs::File&, bool relay);
void retire_public_scope(user::Process&);
/// Scanout remains live through a cooperative handoff. An active-login
/// channel expires as soon as the login loses the physical seat.
enum class SeatBinding { scanout, active_login };

/** Tie an unpublished transport to a running image and optionally a seat
 * epoch. False if the epoch was withdrawn. A zero epoch cannot fail.
 * reply_bytes is zero unless the provider uses fixed-size replies.
 */
bool bind_live_transport(vfs::File& unpublished, user::Process& owner, unsigned reply_bytes,
                         uint64_t seat_epoch = 0, SeatBinding binding = SeatBinding::scanout);
void bind_seat_transport(vfs::File& unpublished, user::Process& owner);
void withdraw_stale_seat_transports(SeatBinding binding = SeatBinding::scanout);
void retire_image_transports(user::Process& owner);
/// Prevent a different process or a later image from using this control channel.
/// Remote-auth connections additionally require the caller's active profile.
void bind_image_transport(vfs::File& unpublished, const tunix_service_peer&);
void bind_service_transport(vfs::File& unpublished);
void revoke_private_transport(vfs::File&);
long create_service_scope(user::Process& publisher, vfs::File*& publication,
                          vfs::File*& connection);
/** Read the immutable login, provider and seat observations on a pinned
 * service endpoint. Returns false for other files. Recheck the seat epoch
 * and process incarnation before an operation that requires a live grant.
 */
bool snapshot_service_peer(const vfs::File&, tunix_login_peer&, tunix_service_peer&,
                           uint64_t& seat);
/** Discovery for one signed unlock supervisor, pinned to the current account publisher. */
long create_unlock_delegation(user::Process&, vfs::File*& result);
long create_gpu_delegation(user::Process&, int source, vfs::File*& result);
long create_display_policy_delegation(user::Process&, int source, vfs::File*& result);
long create_compositor_delegation(user::Process&, int source, vfs::File*& result);
long create_user_delegation(user::Process&, int source, vfs::File*& result);
/// Trusted launch only. Copy the original supervisor's NIC scope to one
/// unpublished recipient without publication, restart or delegation rights.
long create_nic_delegation(user::Process& recipient, int source, vfs::File*& result,
                           service_instance::DeviceIdentity& device);
// Caller image lock serializes replacements by the exact original supervisor.
long prepare_service_restart(int descriptor, uint32_t role, vfs::File*& retained,
                             service_instance::DeviceIdentity& device);
void replace_service_scope(vfs::File& retained, vfs::File& prepared);
long service_query(int descriptor, uintptr_t output);
// Explicit connection capability, returning a pinned exact active provider.
long service_provider(int descriptor, uint32_t role, user::Process*& result);
vfs::File* shared_file(user::SharedObject& object, uint32_t uid, uint32_t gid, unsigned flags,
                       bool resizable, unsigned mode = 0600);
long shared_resize(vfs::File&, size_t bytes, vfs::FileSizeLimit&);
long named_memory_open(uintptr_t name, unsigned flags, unsigned mode, bool semaphore,
                       unsigned value);
long named_memory_unlink(uintptr_t name, bool semaphore);
long shared_create(size_t bytes, unsigned flags);
long memfd_create(uintptr_t name, uint64_t flags);
long memfd_control(int descriptor, uint64_t seals, bool add);
long shared_control(int descriptor, unsigned seals, bool add);
/** Pin a sealed, nonresizable shared FD and map its prefix read-only in target. */
long map_sealed_shared(int descriptor, user::Space& target, size_t bytes, uint64_t& identity);
long shared_map(const vfs::Descriptor& description, uintptr_t hint, size_t bytes,
                unsigned permissions, size_t offset, unsigned placement, bool private_copy);
long service_scope(unsigned flags);
long service_listen(int scope, uintptr_t name, unsigned type, unsigned backlog);
long service_connect(int scope, uintptr_t name, unsigned flags);
long service_accept(int listener, unsigned flags);
}
