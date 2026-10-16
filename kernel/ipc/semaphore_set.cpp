#include <kernel/ipc.hpp>
#include <kernel/heap.hpp>
#include "../proc/user_internal.hpp"
#include <tunix/sysv.h>
#include <new>

namespace kernel::ipc {
namespace {
constexpr unsigned maximum_sets = 64, maximum_sems = 32, maximum_ops = 64;
constexpr int maximum_value = 32767;

struct Semaphore {
    int value = 0, pid = 0;
    unsigned waiting = 0, zero = 0;
};

struct Undo {
    user::Process* process = nullptr;
    int adjustment[maximum_sems]{};
};

struct Set {
    unsigned references = 1;
    int id, key;
    uint32_t charge;
    unsigned count;
    tunix_ipc_perm permission;
    SpinLock lock;
    bool removed = false;
    uint64_t sequence = 0;
    thread::WaitQueue changed;
    Semaphore semaphores[maximum_sems];
    Undo undo[user::max_processes];
};

SpinLock registry_lock;
Set* sets[maximum_sets];
unsigned allocated;

struct Charge {
    uint32_t uid;
    unsigned count;
} charges[maximum_sets];

int next_id = 1;

void put(Set* set) {
    if (__atomic_sub_fetch(&set->references, 1u, __ATOMIC_ACQ_REL))
        return;
    {
        LockedIrq guard(registry_lock);
        --allocated;
        for (auto& charge : charges)
            if (charge.count && charge.uid == set->charge) {
                --charge.count;
                break;
            }
    }
    set->~Set();
    memory::deallocate(set);
}

struct Lease {
    Set* set = nullptr;

    explicit Lease(int id) {
        LockedIrq guard(registry_lock);
        for (auto* entry : sets)
            if (entry && entry->id == id) {
                set = entry;
                __atomic_add_fetch(&set->references, 1u, __ATOMIC_RELAXED);
                break;
            }
    }

    ~Lease() {
        if (set)
            put(set);
    }
};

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
    for (auto& row : set.undo)
        for (unsigned i = first; i < first + count; ++i)
            row.adjustment[i] = 0;
}
}

long semaphore_get(int key, int count, unsigned flags) {
    auto& process = *user::current_task()->process;
    if (user::capability_mode(process))
        return -TU_EPERM;
    if (count < 0 || count > int(maximum_sems) || (flags & ~(0777u | TU_IPC_CREAT | TU_IPC_EXCL)))
        return -TU_EINVAL;
    const auto credentials = user::credentials(process);
    // Allocate before the registry lock; a concurrent creator is resolved below.
    Set* candidate = nullptr;
    if ((flags & TU_IPC_CREAT) || key == TU_IPC_PRIVATE) {
        auto* storage = memory::allocate(sizeof(Set), alignof(Set));
        if (!storage)
            return -TU_ENOMEM;
        candidate = new (storage) Set{};
    }
    Set* existing = nullptr;
    long result = -TU_ENOENT;
    {
        LockedIrq guard(registry_lock);
        unsigned empty = maximum_sets;
        for (unsigned i = 0; i < maximum_sets; ++i) {
            if (!sets[i])
                empty = i;
            else if (key != TU_IPC_PRIVATE && sets[i]->key == key) {
                existing = sets[i];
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
            if (!count)
                result = -TU_EINVAL;
            else if (allocated == maximum_sets || empty == maximum_sets || next_id == INT32_MAX ||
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
                candidate->count = unsigned(count);
                candidate->permission = {credentials.user.effective, credentials.group.effective,
                                         credentials.user.effective, credentials.group.effective,
                                         flags & 0777};
                sets[empty] = candidate;
                result = candidate->id;
                candidate = nullptr;
            }
        }
    }
    if (candidate) {
        candidate->~Set();
        memory::deallocate(candidate);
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
    uint16_t values[maximum_sems]{};
    if (command == TU_IPC_SET &&
        !user::copy_from(*process.space, &status, argument, sizeof(status)))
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
            LockedIrq registry(registry_lock);
            for (auto& entry : sets)
                if (entry == &set)
                    entry = nullptr;
            set.removed = true;
            removed = changed = true;
            break;
        }
        case TU_SEM_GETPID:
            result = set.semaphores[number].pid;
            break;
        case TU_GETVAL:
            result = set.semaphores[number].value;
            break;
        case TU_GETNCNT:
            result = set.semaphores[number].waiting;
            break;
        case TU_GETZCNT:
            result = set.semaphores[number].zero;
            break;
        case TU_GETALL:
            for (unsigned i = 0; i < set.count; ++i)
                values[i] = uint16_t(set.semaphores[i].value);
            break;
        case TU_SETVAL:
            if (argument > maximum_value)
                return -TU_ERANGE;
            set.semaphores[number].value = int(argument);
            set.semaphores[number].pid = process.pid;
            reset_undo(set, number, 1);
            changed = true;
            break;
        case TU_SETALL:
            for (unsigned i = 0; i < set.count; ++i)
                if (values[i] > maximum_value)
                    return -TU_ERANGE;
            for (unsigned i = 0; i < set.count; ++i) {
                set.semaphores[i].value = values[i];
                set.semaphores[i].pid = process.pid;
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
    if (removed)
        put(&set); // Namespace reference; the lease still pins blocked operations.
    if ((command == TU_IPC_STAT &&
         !user::copy_to(*process.space, argument, &status, sizeof(status))) ||
        (command == TU_GETALL &&
         !user::copy_to(*process.space, argument, values, set.count * sizeof(values[0]))))
        return -TU_EFAULT;
    return result;
}

long semaphore_operate(int id, uintptr_t address, size_t count) {
    auto& process = *user::current_task()->process;
    if (user::capability_mode(process))
        return -TU_EPERM;
    if (!count)
        return -TU_EINVAL;
    if (count > maximum_ops)
        return -TU_E2BIG;
    tunix_sembuf operations[maximum_ops];
    if (!user::copy_from(*process.space, operations, address, count * sizeof(operations[0])))
        return -TU_EFAULT;
    Lease lease(id);
    if (!lease.set)
        return -TU_EINVAL;
    auto& set = *lease.set;
    unsigned access = 0;
    bool undo = false;
    for (size_t i = 0; i < count; ++i) {
        if (operations[i].sem_num >= set.count)
            return -TU_EFBIG;
        if (operations[i].sem_flg & ~(TU_IPC_NOWAIT | TU_SEM_UNDO))
            return -TU_EINVAL;
        access |= operations[i].sem_op ? 2u : 4u;
        undo |= (operations[i].sem_flg & TU_SEM_UNDO) && operations[i].sem_op;
    }
    const auto credentials = user::credentials(process);
    for (;;) {
        uint64_t sequence;
        unsigned blocked = 0;
        bool zero = false, complete = false;
        {
            LockedIrq guard(set.lock);
            if (set.removed)
                return -TU_EIDRM;
            if (!allowed(set, credentials, access))
                return -TU_EACCES;
            int values[maximum_sems], adjustments[maximum_sems]{};
            Undo* row = nullptr;
            Undo* empty = nullptr;
            for (auto& entry : set.undo) {
                if (entry.process == &process)
                    row = &entry;
                if (!entry.process)
                    empty = &entry;
            }
            if (undo && !row && !empty)
                return -TU_ENOSPC;
            for (unsigned i = 0; i < set.count; ++i) {
                values[i] = set.semaphores[i].value;
                if (row)
                    adjustments[i] = row->adjustment[i];
            }
            complete = true;
            for (size_t i = 0; i < count; ++i) {
                const auto& operation = operations[i];
                auto& value = values[operation.sem_num];
                if ((!operation.sem_op && value) ||
                    (operation.sem_op < 0 && value < -operation.sem_op)) {
                    if (operation.sem_flg & TU_IPC_NOWAIT)
                        return -TU_EAGAIN;
                    blocked = operation.sem_num;
                    zero = !operation.sem_op;
                    complete = false;
                    break;
                }
                if (value + operation.sem_op > maximum_value)
                    return -TU_ERANGE;
                value += operation.sem_op;
                if (operation.sem_flg & TU_SEM_UNDO) {
                    adjustments[operation.sem_num] -= operation.sem_op;
                    if (adjustments[operation.sem_num] < -maximum_value ||
                        adjustments[operation.sem_num] > maximum_value)
                        return -TU_ERANGE;
                }
            }
            if (complete) {
                if (undo && !row) {
                    row = empty;
                    *row = {};
                    row->process = &process;
                }
                for (unsigned i = 0; i < set.count; ++i) {
                    set.semaphores[i].value = values[i];
                    if (row)
                        row->adjustment[i] = adjustments[i];
                }
                for (size_t i = 0; i < count; ++i)
                    set.semaphores[operations[i].sem_num].pid = process.pid;
                publish(set);
            } else {
                ++(zero ? set.semaphores[blocked].zero : set.semaphores[blocked].waiting);
                sequence = __atomic_load_n(&set.sequence, __ATOMIC_RELAXED);
            }
        }
        if (complete) {
            set.changed.wake_all();
            return 0;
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
                &context, UINT64_MAX, true);
        }
        {
            LockedIrq guard(set.lock);
            --(zero ? set.semaphores[blocked].zero : set.semaphores[blocked].waiting);
            if (set.removed)
                return -TU_EIDRM;
        }
        if (waited == thread::WaitResult::interrupted)
            return -TU_EINTR;
    }
}

void semaphore_exit(user::Process& process) {
    // Last-thread retirement, before zombie publication. Fork does not copy undo;
    // exec keeps the Process and therefore its adjustments. No process pointer
    // remains in a live set after this hook completes.
    for (unsigned slot = 0; slot < maximum_sets; ++slot) {
        Set* set;
        {
            LockedIrq guard(registry_lock);
            set = sets[slot];
            if (set)
                __atomic_add_fetch(&set->references, 1u, __ATOMIC_RELAXED);
        }
        if (!set)
            continue;
        bool changed = false;
        {
            LockedIrq guard(set->lock);
            for (auto& row : set->undo)
                if (row.process == &process) {
                    for (unsigned i = 0; i < set->count; ++i) {
                        int value = set->semaphores[i].value + row.adjustment[i];
                        // Linux-compatible bounded recovery when intervening
                        // operations make the entire adjustment impossible.
                        set->semaphores[i].value = value < 0               ? 0
                                                   : value > maximum_value ? maximum_value
                                                                           : value;
                        if (row.adjustment[i])
                            set->semaphores[i].pid = process.pid;
                    }
                    row = {};
                    publish(*set);
                    changed = true;
                }
        }
        if (changed)
            set->changed.wake_all();
        put(set);
    }
}
}
