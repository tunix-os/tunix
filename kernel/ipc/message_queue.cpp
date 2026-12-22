// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "funded.hpp"
#include <kernel/ipc_namespace.hpp>
#include <kernel/ipc.hpp>
#include <kernel/heap.hpp>
#include <kernel/ipc_queue_limits.hpp>
#include <kernel/object_index.hpp>
#include <kernel/tuning.hpp>
#include "../proc/user_internal.hpp"
#include <tunix/sysv.h>
#include <new>

namespace kernel::ipc {
namespace {
struct Message {
    ObjectNode order;
    Message* previous = nullptr;
    Message* next = nullptr;
    int64_t type;
    size_t bytes;

    unsigned char* data() {
        return reinterpret_cast<unsigned char*>(this + 1);
    }
};

struct Queue {
    ObjectNode id_index, key_index;
    unsigned references = 1;
    int id, key;
    tunix_ipc_perm permission;
    SpinLock lock;
    bool removed = false, receiving = false;
    Message* first = nullptr;
    Message* last = nullptr;
    ObjectIndex by_type;
    size_t count = 0, bytes = 0, limit;
    uint64_t serial = 0;
    int send_pid = 0, receive_pid = 0;
    uint64_t sequence = 0;
    thread::WaitQueue changed;
};

// Lookups contend only within their namespace. Creation and removal also
// update aggregate resource budgets in registry -> admission order.
SpinLock admission;
size_t registered;

SystemVNames& registry() {
    return current_namespace().messages;
}

void put(Queue* queue) {
    if (__atomic_sub_fetch(&queue->references, 1u, __ATOMIC_ACQ_REL))
        return;
    while (auto* entry = queue->first) {
        queue->first = entry->next;
        ipc::funded::deallocate(entry);
    }
    queue->~Queue();
    ipc::funded::deallocate(queue);
}

Queue* pin(ObjectNode* node) {
    if (!node)
        return nullptr;
    auto* queue = static_cast<Queue*>(node->object);
    __atomic_add_fetch(&queue->references, 1u, __ATOMIC_RELAXED);
    return queue;
}

Queue* find_key(int key) {
    return key == TU_IPC_PRIVATE ? nullptr : pin(registry().keys.find(uint32_t(key)));
}

struct Lease {
    Queue* queue = nullptr;

    explicit Lease(int id) {
        if (id > 0) {
            LockedIrq guard(registry().lock);
            queue = pin(registry().ids.find(unsigned(id)));
        }
    }

    ~Lease() {
        if (queue)
            put(queue);
    }
};

bool owner(const Queue& queue, const security::Credentials& credentials) {
    return !credentials.user.effective || credentials.user.effective == queue.permission.uid ||
           credentials.user.effective == queue.permission.cuid;
}

bool allowed(const Queue& queue, const security::Credentials& credentials, unsigned mode) {
    return credentials.allows(queue.permission.mode, queue.permission.uid, queue.permission.gid,
                              mode);
}

void publish(Queue& queue) {
    __atomic_add_fetch(&queue.sequence, 1, __ATOMIC_RELEASE);
}

thread::WaitResult wait(Queue& queue, uint64_t sequence) {
    struct Context {
        Queue* queue;
        uint64_t sequence;
    } context{&queue, sequence};

    user::InterruptWait registration(queue.changed);
    return queue.changed.wait(
        [](void* pointer) {
            auto& context = *static_cast<Context*>(pointer);
            return __atomic_load_n(&context.queue->sequence, __ATOMIC_ACQUIRE) != context.sequence;
        },
        &context, UINT64_MAX, true);
}

Message* select(const Queue& queue, int64_t type) {
    if (!type)
        return queue.first;
    const auto key = type > 0 ? static_cast<unsigned __int128>(type) << 64 : 0;
    auto* node = queue.by_type.lower_bound(key);
    if (!node)
        return nullptr;
    auto* message = static_cast<Message*>(node->object);
    // Unsigned negation handles LONG_MIN without overflow.
    return (type > 0 ? message->type == type : uint64_t(message->type) <= 0 - uint64_t(type))
               ? message
               : nullptr;
}

void unlink(Queue& queue, Message& message) {
    if (message.previous)
        message.previous->next = message.next;
    else
        queue.first = message.next;
    if (message.next)
        message.next->previous = message.previous;
    else
        queue.last = message.previous;
    if (!queue.by_type.remove(message.order))
        debug::panic("sysv-msg", "missing typed message");
    queue.bytes -= message.bytes;
    --queue.count;
}

}

long message_get(int key, unsigned flags) {
    auto& process = *user::current_task()->process;
    if (user::capability_mode(process))
        return -TU_EPERM;
    if (flags & ~(0777u | TU_IPC_CREAT | TU_IPC_EXCL))
        return -TU_EINVAL;
    const auto credentials = user::credentials(process);
    Queue* existing;
    {
        LockedIrq guard(registry().lock);
        existing = find_key(key);
    }
    long result = -TU_ENOENT;
    if (!existing && ((flags & TU_IPC_CREAT) || key == TU_IPC_PRIVATE)) {
        auto* storage = ipc::funded::allocate(sizeof(Queue), alignof(Queue));
        auto* candidate = storage ? new (storage) Queue{} : nullptr;
        result = candidate ? -TU_ENOSPC : -TU_ENOMEM;
        {
            LockedIrq guard(registry().lock);
            existing = find_key(key);
            LockedIrq accounting(admission);
            if (!existing && candidate && registry().next_id != INT32_MAX &&
                registered < tuning::get(tuning::sysv_msgmni)) {
                ++registered;
                candidate->id = registry().next_id++;
                candidate->key = key;
                candidate->limit = tuning::get(tuning::sysv_msgmnb);
                candidate->permission = {credentials.user.effective, credentials.group.effective,
                                         credentials.user.effective, credentials.group.effective,
                                         flags & 0777};
                if (!registry().ids.insert(candidate->id_index, unsigned(candidate->id),
                                           candidate) ||
                    (key != TU_IPC_PRIVATE &&
                     !registry().keys.insert(candidate->key_index, uint32_t(key), candidate)))
                    debug::panic("sysv-msg", "duplicate queue registration");
                return candidate->id;
            }
        }
        if (candidate)
            put(candidate);
    }
    if (existing) {
        {
            LockedIrq guard(existing->lock);
            if ((flags & (TU_IPC_CREAT | TU_IPC_EXCL)) == (TU_IPC_CREAT | TU_IPC_EXCL))
                result = -TU_EEXIST;
            else if (existing->removed)
                result = -TU_EIDRM;
            else if (!allowed(*existing, credentials, ((flags >> 6) | (flags >> 3) | flags) & 6))
                result = -TU_EACCES;
            else
                result = existing->id;
        }
        put(existing);
    }
    return result;
}

long message_control(int id, int command, uintptr_t address) {
    auto& process = *user::current_task()->process;
    if (user::capability_mode(process))
        return -TU_EPERM;
    Lease lease(id);
    if (!lease.queue)
        return -TU_EINVAL;
    auto& queue = *lease.queue;
    const auto credentials = user::credentials(process);
    tunix_msqid_ds status{};
    if (command == TU_IPC_SET && !user::copy_from(*process.space, &status, address, sizeof(status)))
        return -TU_EFAULT;
    const bool resource_admin = command == TU_IPC_SET && user::may_administer_machine(process);
    bool changed = false, removed = false;
    {
        LockedIrq guard(queue.lock);
        if (queue.removed)
            return -TU_EIDRM;
        if (command == TU_IPC_STAT) {
            if (!allowed(queue, credentials, 4))
                return -TU_EACCES;
            status.msg_perm = queue.permission;
            status.msg_qnum = queue.count;
            status.msg_cbytes = queue.bytes;
            status.msg_qbytes = queue.limit;
            status.msg_lspid = queue.send_pid;
            status.msg_lrpid = queue.receive_pid;
        } else if (command == TU_IPC_SET || command == TU_IPC_RMID) {
            if (!owner(queue, credentials))
                return -TU_EPERM;
            if (command == TU_IPC_SET) {
                if (status.msg_qbytes > INT32_MAX)
                    return -TU_EINVAL;
                if (credentials.user.effective && (status.msg_perm.uid != queue.permission.uid ||
                                                   (status.msg_perm.gid != queue.permission.gid &&
                                                    !credentials.member(status.msg_perm.gid))))
                    return -TU_EPERM;
                if (status.msg_qbytes > tuning::get(tuning::sysv_msgmnb) && !resource_admin)
                    return -TU_EPERM;
                queue.permission.uid = status.msg_perm.uid;
                queue.permission.gid = status.msg_perm.gid;
                queue.permission.mode = status.msg_perm.mode & 0777;
                queue.limit = status.msg_qbytes;
            } else {
                LockedIrq gate(registry().lock);
                LockedIrq accounting(admission);
                --registered;
                if (!registry().ids.remove(queue.id_index) ||
                    (queue.key != TU_IPC_PRIVATE && !registry().keys.remove(queue.key_index)))
                    debug::panic("sysv-msg", "missing queue registration");
                queue.removed = true;
                removed = true;
            }
            publish(queue);
            changed = true;
        } else
            return -TU_EINVAL;
    }
    if (changed)
        queue.changed.wake_all();
    if (removed)
        put(&queue);
    if (command == TU_IPC_STAT && !user::copy_to(*process.space, address, &status, sizeof(status)))
        return -TU_EFAULT;
    return 0;
}

long message_send(int id, uintptr_t address, size_t bytes, unsigned flags) {
    auto& process = *user::current_task()->process;
    if (user::capability_mode(process))
        return -TU_EPERM;
    if (bytes > tuning::get(tuning::sysv_msgmax) || (flags & ~TU_IPC_NOWAIT))
        return -TU_EINVAL;
    int64_t type;
    if (!user::copy_from(*process.space, &type, address, sizeof(type)))
        return -TU_EFAULT;
    if (type <= 0)
        return -TU_EINVAL;
    if (bytes && address > UINTPTR_MAX - sizeof(type))
        return -TU_EFAULT;

    struct Pending {
        Message* message;

        ~Pending() {
            ipc::funded::deallocate(message);
        }
    };

    auto* storage = ipc::funded::allocate(sizeof(Message) + bytes, alignof(Message));
    if (!storage)
        return -TU_ENOMEM;
    Pending pending{new (storage) Message{{}, nullptr, nullptr, type, bytes}};
    if (bytes &&
        !user::copy_from(*process.space, pending.message->data(), address + sizeof(type), bytes))
        return -TU_EFAULT;
    Lease lease(id);
    if (!lease.queue)
        return -TU_EINVAL;
    auto& queue = *lease.queue;
    const auto credentials = user::credentials(process);
    for (;;) {
        uint64_t sequence;
        bool sent = false;
        {
            LockedIrq guard(queue.lock);
            if (queue.removed)
                return -TU_EIDRM;
            if (!allowed(queue, credentials, 2))
                return -TU_EACCES;
            // Linux bounds both bytes and record count by msg_qbytes,
            // including queues containing only zero-length messages.
            if (queue.count < queue.limit && queue.bytes <= queue.limit &&
                bytes <= queue.limit - queue.bytes) {
                if (!queue.count)
                    queue.serial = 0;
                if (queue.serial == UINT64_MAX)
                    return -TU_EOVERFLOW;
                auto& message = *pending.message;
                const auto key = (static_cast<unsigned __int128>(type) << 64) | ++queue.serial;
                if (!queue.by_type.insert(message.order, key, &message))
                    debug::panic("sysv-msg", "duplicate message order");
                message.previous = queue.last;
                if (queue.last)
                    queue.last->next = &message;
                else
                    queue.first = &message;
                queue.last = &message;
                pending.message = nullptr;
                ++queue.count;
                queue.bytes += bytes;
                queue.send_pid = process.pid;
                publish(queue);
                sent = true;
            } else if (flags & TU_IPC_NOWAIT)
                return -TU_EAGAIN;
            sequence = __atomic_load_n(&queue.sequence, __ATOMIC_RELAXED);
        }
        if (sent) {
            queue.changed.wake_all();
            return 0;
        }
        if (wait(queue, sequence) == thread::WaitResult::interrupted)
            return -TU_EINTR;
    }
}

long message_receive(int id, uintptr_t address, size_t bytes, int64_t type, unsigned flags) {
    auto& process = *user::current_task()->process;
    if (user::capability_mode(process))
        return -TU_EPERM;
    if (flags & ~(TU_IPC_NOWAIT | TU_MSG_NOERROR))
        return -TU_EINVAL;
    Lease lease(id);
    if (!lease.queue)
        return -TU_EINVAL;
    auto& queue = *lease.queue;
    const auto credentials = user::credentials(process);
    for (;;) {
        uint64_t sequence;
        Message* message = nullptr;
        size_t copied = 0;
        {
            LockedIrq guard(queue.lock);
            if (queue.removed)
                return -TU_EIDRM;
            if (!allowed(queue, credentials, 4))
                return -TU_EACCES;
            if (!queue.receiving)
                message = select(queue, type);
            if (message) {
                if (bytes < message->bytes && !(flags & TU_MSG_NOERROR))
                    return -TU_E2BIG;
                copied = bytes < message->bytes ? bytes : message->bytes;
                queue.receiving = true;
            } else if (flags & TU_IPC_NOWAIT)
                return -TU_ENOMSG;
            sequence = __atomic_load_n(&queue.sequence, __ATOMIC_RELAXED);
        }
        if (message) {
            // The queue lease and receive reservation keep the message alive
            // through copyout, including concurrent append and IPC_RMID.
            bool success =
                user::copy_to(*process.space, address, &message->type, sizeof(message->type));
            if (success && copied)
                success = address <= UINTPTR_MAX - sizeof(message->type) &&
                          user::copy_to(*process.space, address + sizeof(message->type),
                                        message->data(), copied);
            {
                LockedIrq guard(queue.lock);
                if (success) {
                    unlink(queue, *message);
                    queue.receive_pid = process.pid;
                }
                queue.receiving = false;
                publish(queue);
            }
            if (success)
                ipc::funded::deallocate(message);
            queue.changed.wake_all();
            return success ? long(copied) : -TU_EFAULT;
        }
        if (wait(queue, sequence) == thread::WaitResult::interrupted)
            return -TU_EINTR;
    }
}

void retire_messages(Namespace& names) {
    auto& objects = names.messages;
    while (auto* node = objects.ids.lower_bound(0)) {
        auto* value = static_cast<Queue*>(node->object);
        objects.ids.remove(value->id_index);
        if (value->key != TU_IPC_PRIVATE)
            objects.keys.remove(value->key_index);
        {
            LockedIrq guard(admission);
            --registered;
        }
        put(value);
    }
}
}
