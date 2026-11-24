#pragma once
#include <kernel/poll.hpp>
#include <tunix/login.h>
#include <tunix/network_service.h>
#include <kernel/service_device_identity.hpp>
#include <kernel/vfs.hpp>

namespace kernel::user {
struct Process;
struct SharedObject;
}

namespace kernel::ipc {
struct PosixQueueNotification;
extern const vfs::Operations fifo_operations;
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
long semaphore_operate(int id, uintptr_t operations, size_t count);
void semaphore_exit(user::Process& process);
struct TransportAccounting {
    bool (*charge)(size_t);
    void (*uncharge)(size_t);
};

/// Shared byte budget for pathname sockets and dynamically allocated socket control records.
extern const TransportAccounting local_socket_accounting;

/** Returns two owning endpoint references. The caller publishes or drops both.
 * A provided static accounting policy funds the backing in bytes. */
long create_transport(unsigned flags, TransportKind kind, vfs::File* (&files)[2],
                      const TransportAccounting* = nullptr);
void set_peer(vfs::File& unpublished, const tunix_ucred& peer);
/// Borrow the immutable peer snapshot while owning the transport file.
const tunix_ucred& transport_peer(const vfs::File&);
/// Private connection handles remain pinned by the public socket wrapper.
long transfer_socket(vfs::File&, vfs::Transfer&, size_t, unsigned flags, bool send);
long message_socket(vfs::File&, uintptr_t header, unsigned flags, bool send,
                    uint64_t outer_rights);
void shutdown_socket(vfs::File&, int how, bool drain);
/** Append admitted SCM_RIGHTS owners to the caller's fixed-size slots.
 * The caller releases any collected owners on error and after publication. */
long collect_socket_rights(user::Process&, uintptr_t control, size_t bytes,
                           vfs::Descriptor* slots, unsigned& count);
long nic_buffer_map(int, bool, uint64_t&, uint64_t&, uint32_t&);
long network_delegate(uintptr_t);
long nic_queue_control(unsigned, uintptr_t);
void nic_queues_retire(user::Process&);
long service_peer(int descriptor, tunix_service_peer&);
void set_login_peer(vfs::File& unpublished, const tunix_login_peer&);
void set_service_peer(vfs::File& unpublished, const tunix_service_peer& peer);
// Before publication only. Server endpoints of a controlled service cannot
// survive exec; anonymous transports already prohibit descriptor transfer.
uint64_t account_incarnation();
void retire_account_scope(user::Process&);
void bind_profile_transport(vfs::File& unpublished, uint64_t process, uint64_t image);
void bind_service_transport(vfs::File& unpublished);
long create_service_scope(user::Process& publisher, vfs::File*& publication,
                          vfs::File*& connection);
// Trusted launch only: snapshot an original supervisor's NIC scope for one
// unpublished network recipient. No authority to publish, restart or redelegate.
bool snapshot_service_peer(const vfs::File&, tunix_login_peer&, tunix_service_peer&);
long create_user_delegation(user::Process&, int source, vfs::File*& result);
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
long shared_control(int descriptor, unsigned seals, bool add);
long shared_map(int descriptor, uintptr_t hint, size_t bytes, unsigned permissions, size_t offset);
long service_scope(unsigned flags);
long service_listen(int scope, uintptr_t name, unsigned type, unsigned backlog);
long service_connect(int scope, uintptr_t name, unsigned flags);
long service_accept(int listener, unsigned flags);
}
