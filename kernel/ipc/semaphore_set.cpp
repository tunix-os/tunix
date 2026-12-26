// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "funded.hpp"
#include "status.hpp"
#include <kernel/ipc_namespace.hpp>
#include <kernel/ipc.hpp>
#include <kernel/heap.hpp>
#include <kernel/ipc_queue_limits.hpp>
#include <kernel/tuning.hpp>
#include "../proc/user_internal.hpp"
#include <tunix/sysv.h>
#include <new>

namespace kernel::ipc {
struct Semaphore {
    int value = 0, pid = 0;
    unsigned waiting = 0, zero = 0;
};

struct SemaphoreSet;

struct SemaphoreUndo {
    task_resource::Ticket charge;
    ObjectNode node;
    ObjectIndex entries;
    user::Process* process = nullptr;
    SemaphoreSet* set = nullptr;
    SemaphoreUndo** previous = nullptr;
    SemaphoreUndo* next = nullptr;
};

struct SemaphoreSet {
    ObjectNode id_index, key_index;
    unsigned references = 1;
    int id, key;
    unsigned count;
    tunix_ipc_perm permission;
    SpinLock lock;
    bool removed = false;
    uint64_t sequence = 0;
    thread::WaitQueue changed;
    ObjectIndex undo;

    Semaphore* semaphores() {
        return reinterpret_cast<Semaphore*>(this + 1);
    }
};

namespace {
using Undo = SemaphoreUndo;
using Set = SemaphoreSet;
constexpr auto maximum_value = sysv_semaphore_limits::value;

struct UndoEntry {
    task_resource::Ticket charge;
    ObjectNode node;
    UndoEntry* spare_next = nullptr;
    int adjustment = 0;
};

// Lookups contend only within their namespace. Creation and removal also
// update aggregate resource budgets in registry -> admission order.
SpinLock admission;
size_t registered;

SystemVNames& registry() {
    return current_namespace().semaphores;
}

SpinLock undo_membership; // Set lock first whenever both are needed.
size_t registered_semaphores;

template <class T> T* allocate_undo(long& error) {
    error = -TU_ENOSPC;
    task_resource::Ticket charge;
    if (task_resource::reserve(charge, task_resource::Kind::metadata, task_resource::Origin::user,
                               sizeof(T)) != task_resource::Error::none)
        return nullptr;
    error = -TU_ENOMEM;
    auto* storage = ipc::funded::allocate(sizeof(T), alignof(T));
    if (!storage)
        return nullptr;
    auto* entry = new (storage) T;
    entry->charge = static_cast<task_resource::Ticket&&>(charge);
    entry->charge.commit();
    return entry;
}

template <class T> void free_undo(T& entry) {
    auto charge = static_cast<task_resource::Ticket&&>(entry.charge);
    entry.~T();
    if (!ipc::funded::deallocate(&entry))
        debug::panic("sem", "undo reclamation failed");
}

void destroy_undo(Undo* row) {
    if (!row)
        return;
    while (auto* node = row->entries.lower_bound(0)) {
        auto* entry = static_cast<UndoEntry*>(node->object);
        row->entries.remove(*node);
        free_undo(*entry);
    }
    auto* process = row->process;
    free_undo(*row);
    if (process)
        user::put(*process);
}

struct PreparedUndo {
    Undo* row = nullptr;
    UndoEntry* spare = nullptr;
    size_t funded = 0;

    ~PreparedUndo() {
        destroy_undo(row);
        while (auto* entry = take())
            free_undo(*entry);
    }

    UndoEntry* take() {
        auto* entry = spare;
        if (entry)
            spare = entry->spare_next;
        return entry;
    }

    void give(UndoEntry& entry) {
        entry.adjustment = 0;
        entry.spare_next = spare;
        spare = &entry;
    }

    long grow(size_t maximum) {
        if (funded >= maximum)
            debug::panic("sem", "undo work exceeded operation count");
        const auto target = !funded ? 1 : funded <= maximum / 2 ? funded * 2 : maximum;
        for (; funded < target; ++funded) {
            long error;
            auto* entry = allocate_undo<UndoEntry>(error);
            if (!entry)
                return error;
            give(*entry);
        }
        return 0;
    }
};

template <class T> struct Scratch {
    T small[8];
    T* data = small;

    ~Scratch() {
        if (data != small)
            ipc::funded::deallocate(data);
    }

    bool reserve(size_t count) {
        if (count <= sizeof(small) / sizeof(small[0]))
            return true;
        data = static_cast<T*>(ipc::funded::allocate(count * sizeof(T), alignof(T)));
        return data != nullptr;
    }
};

void retain(Set& set) {
    __atomic_add_fetch(&set.references, 1u, __ATOMIC_RELAXED);
}

void put(Set* set) {
    if (__atomic_sub_fetch(&set->references, 1u, __ATOMIC_ACQ_REL))
        return;
    if (set->undo.count())
        debug::panic("sem", "retired set retains undo rows");
    set->~Set();
    ipc::funded::deallocate(set);
}

Set* pin(ObjectNode* node) {
    if (!node)
        return nullptr;
    auto* set = static_cast<Set*>(node->object);
    retain(*set);
    return set;
}

Set* find_key(int key) {
    return key == TU_IPC_PRIVATE ? nullptr : pin(registry().keys.find(uint32_t(key)));
}

struct Lease {
    Set* set = nullptr;

    explicit Lease(int id) {
        if (id > 0) {
            LockedIrq guard(registry().lock);
            set = pin(registry().ids.find(unsigned(id)));
        }
    }

    ~Lease() {
        if (set)
            put(set);
    }
};

void link_undo(Set& set, user::Process& process, Undo& row) {
    user::retain(process);
    row.process = &process;
    row.set = &set;
    if (!set.undo.insert(row.node, process.incarnation, &row))
        debug::panic("sem", "duplicate undo owner");
    LockedIrq membership(undo_membership);
    row.previous = &process.semaphore_undo;
    row.next = process.semaphore_undo;
    if (row.next)
        row.next->previous = &row.next;
    process.semaphore_undo = &row;
}

void unlink_undo(Set& set, Undo& row) {
    if (!set.undo.remove(row.node))
        debug::panic("sem", "missing undo owner");
    LockedIrq membership(undo_membership);
    *row.previous = row.next;
    if (row.next)
        row.next->previous = row.previous;
}

void retire_undo(Set& set) {
    for (;;) {
        Undo* row;
        {
            LockedIrq guard(set.lock);
            auto* node = set.undo.lower_bound(0);
            if (!node)
                return;
            row = static_cast<Undo*>(node->object);
            unlink_undo(set, *row);
        }
        destroy_undo(row);
    }
}

bool owner(const Set& set, const security::Credentials& credentials) {
    return !credentials.user.effective || credentials.user.effective == set.permission.uid ||
           credentials.user.effective == set.permission.cuid;
}

bool allowed(const Set& set, const security::Credentials& credentials, unsigned mode) {
    return credentials.allows(set.permission.mode, set.permission.uid, set.permission.gid, mode);
}

void publish(Set& set) {
    __atomic_add_fetch(&set.sequence, 1, __ATOMIC_RELEASE);
}

void reset_undo(Set& set, unsigned first, unsigned count) {
    for (auto* node = set.undo.lower_bound(0); node; node = set.undo.lower_bound(node->key + 1)) {
        auto& row = *static_cast<Undo*>(node->object);
        for (auto* entry = row.entries.lower_bound(first); entry && entry->key < first + count;
             entry = row.entries.lower_bound(entry->key + 1))
            static_cast<UndoEntry*>(entry->object)->adjustment = 0;
    }
}

}

long semaphore_get(int key, int count, unsigned flags) {
    auto& process = *user::current_task()->process;
    if (user::capability_mode(process))
        return -TU_EPERM;
    if (count < 0 || uint64_t(count) > tuning::get(tuning::sysv_semmsl) ||
        (flags & ~(0777u | TU_IPC_CREAT | TU_IPC_EXCL)))
        return -TU_EINVAL;
    const auto credentials = user::credentials(process);
    Set* existing;
    {
        LockedIrq guard(registry().lock);
        existing = find_key(key);
    }
    long result = -TU_ENOENT;
    if (!existing && ((flags & TU_IPC_CREAT) || key == TU_IPC_PRIVATE)) {
        if (!count)
            return -TU_EINVAL;
        auto* storage =
            ipc::funded::allocate(sizeof(Set) + size_t(count) * sizeof(Semaphore), alignof(Set));
        auto* candidate = storage ? new (storage) Set{} : nullptr;
        if (candidate)
            for (int i = 0; i < count; ++i)
                new (&candidate->semaphores()[i]) Semaphore{};
        result = candidate ? -TU_ENOSPC : -TU_ENOMEM;
        {
            LockedIrq guard(registry().lock);
            existing = find_key(key);
            LockedIrq accounting(admission);
            const auto total = tuning::get(tuning::sysv_semmns);
            if (!existing && candidate && registry().next_id != INT32_MAX &&
                registered < tuning::get(tuning::sysv_semmni) && registered_semaphores <= total &&
                unsigned(count) <= total - registered_semaphores) {
                ++registered;
                candidate->id = registry().next_id++;
                candidate->key = key;
                candidate->count = count;
                candidate->permission = {credentials.user.effective, credentials.group.effective,
                                         credentials.user.effective, credentials.group.effective,
                                         flags & 0777};
                if (!registry().ids.insert(candidate->id_index, unsigned(candidate->id),
                                           candidate) ||
                    (key != TU_IPC_PRIVATE &&
                     !registry().keys.insert(candidate->key_index, uint32_t(key), candidate)))
                    debug::panic("sem", "duplicate set registration");
                registered_semaphores += count;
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
            else if (unsigned(count) > existing->count)
                result = -TU_EINVAL;
            else if (!allowed(*existing, credentials, ((flags >> 6) | (flags >> 3) | flags) & 6))
                result = -TU_EACCES;
            else
                result = existing->id;
        }
        put(existing);
    }
    return result;
}

long semaphore_control(int id, unsigned number, int command, uintptr_t argument) {
    auto& process = *user::current_task()->process;
    if (user::capability_mode(process))
        return -TU_EPERM;
    Lease lease(id);
    if (!lease.set)
        return -TU_EINVAL;
    auto& set = *lease.set;
    const auto credentials = user::credentials(process);
    tunix_semid_ds status{};
    Scratch<uint16_t> storage;
    if ((command == TU_GETALL || command == TU_SETALL) && !storage.reserve(set.count))
        return -TU_ENOMEM;
    auto* values = storage.data;
    if (command == TU_IPC_SET && !read_status(*process.space, argument, status))
        return -TU_EFAULT;
    if (command == TU_SETALL &&
        !user::copy_from(*process.space, values, argument, set.count * sizeof(values[0])))
        return -TU_EFAULT;
    bool changed = false, removed = false;
    long result = 0;
    {
        LockedIrq guard(set.lock);
        const bool admin = command == TU_IPC_SET || command == TU_IPC_RMID;
        const bool write = command == TU_SETALL || command == TU_SETVAL;
        if (set.removed)
            return -TU_EIDRM;
        if (admin ? !owner(set, credentials) : !allowed(set, credentials, write ? 2 : 4))
            return admin ? -TU_EPERM : -TU_EACCES;
        if (command >= TU_SEM_GETPID && command <= TU_SETVAL && command != TU_GETALL &&
            number >= set.count)
            return -TU_EINVAL;
        switch (command) {
        case TU_IPC_STAT:
            status.sem_perm = set.permission;
            status.sem_nsems = set.count;
            break;
        case TU_IPC_SET:
            // Unprivileged owners may retain UID and select a member group only.
            if (credentials.user.effective && (status.sem_perm.uid != set.permission.uid ||
                                               (status.sem_perm.gid != set.permission.gid &&
                                                !credentials.member(status.sem_perm.gid))))
                return -TU_EPERM;
            set.permission.uid = status.sem_perm.uid;
            set.permission.gid = status.sem_perm.gid;
            set.permission.mode = status.sem_perm.mode & 0777;
            changed = true;
            break;
        case TU_IPC_RMID: {
            LockedIrq gate(registry().lock);
            LockedIrq accounting(admission);
            --registered;
            if (!registry().ids.remove(set.id_index) ||
                (set.key != TU_IPC_PRIVATE && !registry().keys.remove(set.key_index)))
                debug::panic("sem", "missing set registration");
            registered_semaphores -= set.count;
            set.removed = true;
            removed = changed = true;
            break;
        }
        case TU_SEM_GETPID:
            result = set.semaphores()[number].pid;
            break;
        case TU_GETVAL:
            result = set.semaphores()[number].value;
            break;
        case TU_GETNCNT:
            result = set.semaphores()[number].waiting;
            break;
        case TU_GETZCNT:
            result = set.semaphores()[number].zero;
            break;
        case TU_GETALL:
            for (unsigned i = 0; i < set.count; ++i)
                values[i] = uint16_t(set.semaphores()[i].value);
            break;
        case TU_SETVAL:
            if (argument > maximum_value)
                return -TU_ERANGE;
            set.semaphores()[number].value = int(argument);
            set.semaphores()[number].pid = process.pid;
            reset_undo(set, number, 1);
            changed = true;
            break;
        case TU_SETALL:
            for (unsigned i = 0; i < set.count; ++i)
                if (values[i] > maximum_value)
                    return -TU_ERANGE;
            for (unsigned i = 0; i < set.count; ++i) {
                set.semaphores()[i].value = values[i];
                set.semaphores()[i].pid = process.pid;
            }
            reset_undo(set, 0, set.count);
            changed = true;
            break;
        default:
            return -TU_EINVAL;
        }
        if (changed)
            publish(set);
    }
    if (changed)
        set.changed.wake_all();
    if (removed) {
        retire_undo(set);
        put(&set); // Namespace reference; the lease still pins blocked operations.
    }
    if ((command == TU_IPC_STAT && !write_status(*process.space, argument, status, set.key)) ||
        (command == TU_GETALL &&
         !user::copy_to(*process.space, argument, values, set.count * sizeof(values[0]))))
        return -TU_EFAULT;
    return result;
}

long semaphore_operate(int id, uintptr_t address, size_t count, uint64_t deadline) {
    auto& process = *user::current_task()->process;
    if (user::capability_mode(process))
        return -TU_EPERM;
    if (!count)
        return -TU_EINVAL;
    if (count > tuning::get(tuning::sysv_semopm))
        return -TU_E2BIG;

    struct Change {
        int value, adjustment;
        UndoEntry* entry;
        bool inserted;
    };

    Scratch<tunix_sembuf> input;
    if (!input.reserve(count))
        return -TU_ENOMEM;
    const auto* operations = input.data;
    if (!user::copy_from(*process.space, input.data, address, count * sizeof(*operations)))
        return -TU_EFAULT;
    Lease lease(id);
    if (!lease.set)
        return -TU_EINVAL;
    auto& set = *lease.set;
    unsigned access = 0;
    size_t undo_operations = 0;
    for (size_t i = 0; i < count; ++i) {
        if (operations[i].sem_num >= set.count)
            return -TU_EFBIG;
        if (operations[i].sem_flg & ~(TU_IPC_NOWAIT | TU_SEM_UNDO))
            return -TU_EINVAL;
        access |= operations[i].sem_op ? 2u : 4u;
        undo_operations += (operations[i].sem_flg & TU_SEM_UNDO) && operations[i].sem_op;
    }
    Scratch<Change> journal;
    if (!journal.reserve(count))
        return -TU_ENOMEM;
    const auto credentials = user::credentials(process);
    PreparedUndo candidate;
    for (;;) {
        uint64_t sequence = 0;
        unsigned blocked = 0;
        bool zero = false, complete = false, need_row = false, need_entry = false;
        {
            LockedIrq guard(set.lock);
            if (set.removed)
                return -TU_EIDRM;
            if (!allowed(set, credentials, access))
                return -TU_EACCES;
            auto* node = set.undo.find(process.incarnation);
            auto* published = node ? static_cast<Undo*>(node->object) : nullptr;
            auto* row = published ? published : candidate.row;
            need_row = undo_operations && !row;
            size_t applied = 0;
            int failure = 0;
            for (; !need_row && applied < count; ++applied) {
                const auto& operation = operations[applied];
                auto& semaphore = set.semaphores()[operation.sem_num];
                const int change = operation.sem_op;
                const int value = semaphore.value;
                if ((!change && value) || (change < 0 && value < -change)) {
                    if (operation.sem_flg & TU_IPC_NOWAIT)
                        failure = -TU_EAGAIN;
                    blocked = operation.sem_num;
                    zero = !change;
                    break;
                }
                if (value + change > maximum_value) {
                    failure = -TU_ERANGE;
                    break;
                }
                UndoEntry* entry = nullptr;
                bool inserted = false;
                int previous = 0;
                if ((operation.sem_flg & TU_SEM_UNDO) && change) {
                    auto* old = row->entries.find(operation.sem_num);
                    if (old) {
                        entry = static_cast<UndoEntry*>(old->object);
                        previous = entry->adjustment;
                    }
                    const int next = previous - change;
                    if (next < -maximum_value - 1 || next > maximum_value) {
                        failure = -TU_ERANGE;
                        break;
                    }
                    if (!entry) {
                        entry = candidate.take();
                        if (!entry) {
                            need_entry = true;
                            break;
                        }
                        if (!row->entries.insert(entry->node, operation.sem_num, entry))
                            debug::panic("sem", "duplicate undo entry");
                        inserted = true;
                    }
                    entry->adjustment = next;
                }
                journal.data[applied] = {value, previous, entry, inserted};
                semaphore.value += change;
            }
            complete = applied == count;
            if (complete) {
                if (undo_operations && !published) {
                    candidate.row = nullptr;
                    link_undo(set, process, *row);
                }
                for (size_t i = 0; i < count; ++i)
                    set.semaphores()[operations[i].sem_num].pid = process.pid;
                publish(set);
            } else {
                // Only the set lock observes tentative writes. Undo each
                // operation in reverse order, including repeated sem_num.
                while (applied) {
                    --applied;
                    const auto& record = journal.data[applied];
                    set.semaphores()[operations[applied].sem_num].value = record.value;
                    if (record.entry) {
                        if (record.inserted) {
                            if (!row->entries.remove(record.entry->node))
                                debug::panic("sem", "missing tentative undo entry");
                            candidate.give(*record.entry);
                        } else
                            record.entry->adjustment = record.adjustment;
                    }
                }
                if (failure)
                    return failure;
                if (!need_row && !need_entry) {
                    ++(zero ? set.semaphores()[blocked].zero : set.semaphores()[blocked].waiting);
                    sequence = __atomic_load_n(&set.sequence, __ATOMIC_RELAXED);
                }
            }
        }
        if (complete) {
            set.changed.wake_all();
            return 0;
        }
        if (need_row) {
            long error;
            candidate.row = allocate_undo<Undo>(error);
            if (!candidate.row)
                return error;
            continue;
        }
        if (need_entry) {
            if (const auto error = candidate.grow(undo_operations))
                return error;
            continue;
        }

        struct Context {
            Set* set;
            uint64_t sequence;
        } context{&set, sequence};

        thread::WaitResult waited;
        {
            user::InterruptWait registration(set.changed);
            waited = set.changed.wait(
                [](void* pointer) {
                    auto& context = *static_cast<Context*>(pointer);
                    return __atomic_load_n(&context.set->sequence, __ATOMIC_ACQUIRE) !=
                           context.sequence;
                },
                &context, deadline, true);
        }
        {
            LockedIrq guard(set.lock);
            --(zero ? set.semaphores()[blocked].zero : set.semaphores()[blocked].waiting);
            if (set.removed)
                return -TU_EIDRM;
        }
        if (waited == thread::WaitResult::timed_out)
            return -TU_EAGAIN;
        if (waited == thread::WaitResult::interrupted)
            return -TU_EINTR;
    }
}

void semaphore_exit(user::Process& process) {
    // Exit takes a set pin while holding the membership lock, then drops
    // that lock before acquiring the set lock. IPC_RMID can safely win.
    for (;;) {
        Set* set;
        {
            LockedIrq membership(undo_membership);
            auto* row = process.semaphore_undo;
            if (!row)
                return;
            set = row->set;
            retain(*set);
        }
        Undo* retired = nullptr;
        bool changed = false;
        {
            LockedIrq guard(set->lock);
            if (auto* node = set->undo.find(process.incarnation)) {
                retired = static_cast<Undo*>(node->object);
                unlink_undo(*set, *retired);
                if (!set->removed) {
                    for (auto* entry = retired->entries.lower_bound(0); entry;
                         entry = retired->entries.lower_bound(entry->key + 1)) {
                        const auto adjustment = static_cast<UndoEntry*>(entry->object)->adjustment;
                        if (!adjustment)
                            continue;
                        auto& semaphore = set->semaphores()[size_t(entry->key)];
                        const int value = semaphore.value + adjustment;
                        semaphore.value = value < 0               ? 0
                                          : value > maximum_value ? maximum_value
                                                                  : value;
                        semaphore.pid = process.pid;
                        changed = true;
                    }
                    if (changed)
                        publish(*set);
                }
            }
        }
        destroy_undo(retired);
        if (changed)
            set->changed.wake_all();
        put(set);
    }
}

void retire_semaphores(Namespace& names) {
    auto& objects = names.semaphores;
    while (auto* node = objects.ids.lower_bound(0)) {
        auto* value = static_cast<Set*>(node->object);
        objects.ids.remove(value->id_index);
        if (value->key != TU_IPC_PRIVATE)
            objects.keys.remove(value->key_index);
        {
            LockedIrq guard(admission);
            --registered;
            registered_semaphores -= value->count;
        }
        put(value);
    }
}
}
