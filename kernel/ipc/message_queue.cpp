#include <kernel/ipc.hpp>
#include <kernel/heap.hpp>
#include <kernel/ram_copy.hpp>
#include "../proc/user_internal.hpp"
#include <tunix/sysv.h>
#include <new>

namespace kernel::ipc {
namespace {
constexpr unsigned maximum_queues = 64, maximum_messages = 64, maximum_payload = 4096;

struct Message {
    int64_t type = 0;
    unsigned bytes = 0;
    int next = -1;
    unsigned char data[maximum_payload];
};

struct Queue {
    unsigned references = 1;
    int id, key;
    uint32_t charge;
    tunix_ipc_perm permission;
    SpinLock lock;
    bool removed = false, receiving = false;
    int first = -1, last = -1;
    unsigned count = 0, bytes = 0, limit = 16384;
    int send_pid = 0, receive_pid = 0;
    uint64_t sequence = 0;
    thread::WaitQueue changed;
    Message messages[maximum_messages];
};

SpinLock registry_lock;
Queue* queues[maximum_queues];
unsigned allocated;

struct Charge {
    uint32_t uid;
    unsigned count;
} charges[maximum_queues];

int next_id = 1;

void put(Queue* queue) {
    if (__atomic_sub_fetch(&queue->references, 1u, __ATOMIC_ACQ_REL))
        return;
    {
        LockedIrq guard(registry_lock);
        --allocated;
        for (auto& charge : charges)
            if (charge.count && charge.uid == queue->charge) {
                --charge.count;
                break;
            }
    }
    queue->~Queue();
    memory::deallocate(queue);
}

struct Lease {
    Queue* queue = nullptr;

    explicit Lease(int id) {
        LockedIrq guard(registry_lock);
        for (auto* entry : queues)
            if (entry && entry->id == id) {
                queue = entry;
                __atomic_add_fetch(&queue->references, 1u, __ATOMIC_RELAXED);
                break;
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

int select(const Queue& queue, int64_t type) {
    int chosen = -1;
    // Negation in unsigned arithmetic also handles LONG_MIN without overflow.
    const uint64_t ceiling = 0 - uint64_t(type);
    for (int index = queue.first; index != -1; index = queue.messages[index].next) {
        const auto current = queue.messages[index].type;
        if (!type || current == type)
            return index;
        if (type < 0 && uint64_t(current) <= ceiling &&
            (chosen == -1 || current < queue.messages[chosen].type))
            chosen = index;
    }
    return chosen;
}
}

long message_get(int key, unsigned flags) {
    auto& process = *user::current_task()->process;
    if (user::capability_mode(process))
        return -TU_EPERM;
    if (flags & ~(0777u | TU_IPC_CREAT | TU_IPC_EXCL))
        return -TU_EINVAL;
    const auto credentials = user::credentials(process);
    Queue* candidate = nullptr;
    if ((flags & TU_IPC_CREAT) || key == TU_IPC_PRIVATE) {
        auto* storage = memory::allocate(sizeof(Queue), alignof(Queue));
        if (!storage)
            return -TU_ENOMEM;
        candidate = new (storage) Queue{};
    }
    Queue* existing = nullptr;
    long result = -TU_ENOENT;
    {
        LockedIrq guard(registry_lock);
        unsigned empty = maximum_queues;
        for (unsigned i = 0; i < maximum_queues; ++i) {
            if (!queues[i])
                empty = i;
            else if (key != TU_IPC_PRIVATE && queues[i]->key == key) {
                existing = queues[i];
                __atomic_add_fetch(&existing->references, 1u, __ATOMIC_RELAXED);
                break;
            }
        }
        if (!existing && candidate) {
            Charge* charge = nullptr;
            Charge* free_charge = nullptr;
            for (auto& entry : charges) {
                if (entry.count && entry.uid == credentials.user.real)
                    charge = &entry;
                if (!entry.count)
                    free_charge = &entry;
            }
            if (allocated == maximum_queues || empty == maximum_queues || next_id == INT32_MAX ||
                (charge && charge->count == 16))
                result = -TU_ENOSPC;
            else {
                if (!charge) {
                    charge = free_charge;
                    *charge = {credentials.user.real, 0};
                }
                ++charge->count;
                ++allocated;
                candidate->id = next_id++;
                candidate->key = key;
                candidate->charge = credentials.user.real;
                candidate->permission = {credentials.user.effective, credentials.group.effective,
                                         credentials.user.effective, credentials.group.effective,
                                         flags & 0777};
                queues[empty] = candidate;
                result = candidate->id;
                candidate = nullptr;
            }
        }
    }
    if (candidate) {
        candidate->~Queue();
        memory::deallocate(candidate);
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
                if (status.msg_qbytes > 65536)
                    return -TU_EINVAL;
                if (credentials.user.effective && (status.msg_perm.uid != queue.permission.uid ||
                                                   (status.msg_perm.gid != queue.permission.gid &&
                                                    !credentials.member(status.msg_perm.gid)) ||
                                                   status.msg_qbytes > queue.limit))
                    return -TU_EPERM;
                queue.permission.uid = status.msg_perm.uid;
                queue.permission.gid = status.msg_perm.gid;
                queue.permission.mode = status.msg_perm.mode & 0777;
                queue.limit = unsigned(status.msg_qbytes);
            } else {
                LockedIrq registry(registry_lock);
                for (auto& entry : queues)
                    if (entry == &queue)
                        entry = nullptr;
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
    if (bytes > maximum_payload || (flags & ~TU_IPC_NOWAIT))
        return -TU_EINVAL;

    struct {
        int64_t type;
        unsigned char data[maximum_payload];
    } message;

    if (!user::copy_from(*process.space, &message, address, sizeof(message.type) + bytes))
        return -TU_EFAULT;
    if (message.type <= 0)
        return -TU_EINVAL;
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
            if (queue.count < maximum_messages && queue.count < queue.limit &&
                queue.bytes <= queue.limit && bytes <= queue.limit - queue.bytes) {
                int index = 0;
                while (queue.messages[index].type)
                    ++index;
                auto& slot = queue.messages[index];
                slot.type = message.type;
                slot.bytes = unsigned(bytes);
                slot.next = -1;
                x86::copy_ram(slot.data, message.data, bytes);
                if (queue.last == -1)
                    queue.first = index;
                else
                    queue.messages[queue.last].next = index;
                queue.last = index;
                ++queue.count;
                queue.bytes += unsigned(bytes);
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
        int index = -1;
        size_t copied = 0;
        {
            LockedIrq guard(queue.lock);
            if (queue.removed)
                return -TU_EIDRM;
            if (!allowed(queue, credentials, 4))
                return -TU_EACCES;
            if (!queue.receiving)
                index = select(queue, type);
            if (index != -1) {
                const auto& slot = queue.messages[index];
                if (bytes < slot.bytes && !(flags & TU_MSG_NOERROR))
                    return -TU_E2BIG;
                copied = bytes < slot.bytes ? bytes : slot.bytes;
                queue.receiving = true;
            } else if (flags & TU_IPC_NOWAIT)
                return -TU_ENOMSG;
            sequence = __atomic_load_n(&queue.sequence, __ATOMIC_RELAXED);
        }
        if (index != -1) {
            // Reservation pins this slot through faultable copyout. Senders may
            // append other slots, but no receiver can consume the reserved one.
            const auto& slot = queue.messages[index];
            bool success = user::copy_to(*process.space, address, &slot.type, sizeof(slot.type));
            if (success && copied)
                success =
                    address <= UINTPTR_MAX - sizeof(slot.type) &&
                    user::copy_to(*process.space, address + sizeof(slot.type), slot.data, copied);
            {
                LockedIrq guard(queue.lock);
                if (success) {
                    int previous = -1;
                    for (int current = queue.first; current != index;
                         current = queue.messages[current].next)
                        previous = current;
                    if (previous == -1)
                        queue.first = slot.next;
                    else
                        queue.messages[previous].next = slot.next;
                    if (queue.last == index)
                        queue.last = previous;
                    queue.bytes -= slot.bytes;
                    --queue.count;
                    queue.messages[index].type = 0;
                    queue.receive_pid = process.pid;
                }
                queue.receiving = false;
                publish(queue);
            }
            queue.changed.wake_all();
            return success ? long(copied) : -TU_EFAULT;
        }
        if (wait(queue, sequence) == thread::WaitResult::interrupted)
            return -TU_EINTR;
    }
}
}
