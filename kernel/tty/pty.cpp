// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/pty.hpp>
#include <kernel/terminal_direct.hpp>
#include <kernel/terminal_service.hpp>
#include <kernel/vfs_namespace.hpp>
#include <kernel/heap.hpp>
#include <kernel/thread.hpp>
#include <kernel/debug.hpp>
#include <kernel/object_index.hpp>
#include <kernel/tuning.hpp>
#include <tunix/pty.h>
#include <tunix/pty_service.h>
#include "../proc/user_internal.hpp"
#include <new>

namespace kernel::terminal::pty {
namespace {
constexpr size_t status_page_bytes = memory::page_size;
constexpr size_t records_per_slab = status_page_bytes / sizeof(tunix_pty_watch);
static_assert(records_per_slab == 64 && sizeof(tunix_pty_watch) == sizeof(tunix_pty_status));

/** Paired watch/status pages. A record is reused after its last pair pin and
 * any uncertain provider ownership retire. Index lock protects free slots. */
struct Slab {
    uint64_t physical[2]{};
    uint64_t available = UINT64_MAX;
    uintptr_t addresses[2]{};
    bool exposed = false;
    Slab *next = nullptr, *available_next = nullptr;

    tunix_pty_watch* watches() const {
        return reinterpret_cast<tunix_pty_watch*>(memory::direct_base + physical[0]);
    }

    tunix_pty_status* statuses() const {
        return reinterpret_cast<tunix_pty_status*>(memory::direct_base + physical[1]);
    }
};

/** One provider incarnation owns its slabs. The root and each pair pin it.
 * Retired incarnations retain separate pages until their last pair is gone. */
struct Provider {
    unsigned references = 1;
    user::Space* space = nullptr;
    uint64_t incarnation = 0;
    Slab *slabs = nullptr, *available = nullptr;
};

/** One pair's kernel policy/lifetime. State protects open/close admission;
 * metadata protects VFS attributes; registry membership/quarantine use index.
 * Never hold either leaf lock across RPC, mapping retirement or allocation. */
struct Pair {
    Instance tty{}; ///< Session association pins are independent of file slots.
    Provider* provider = nullptr;
    Slab* slab = nullptr;
    ObjectNode identity;
    unsigned slot = 0; ///< Stable status-record index for this retained pair.
    unsigned references = 1;
    uint32_t number = 0, uid = 0, gid = 0;
    uint64_t incarnation = 0;
    char name[11]{}, display_name[16]{};
    thread::Mutex metadata;
    SpinLock state;
    ipc::PollSource poll;
    thread::WaitQueue changed;
    uint64_t epoch = 1;
    unsigned slaves = 0;
    bool closed = false, ever_slave = false, locked = true, granted = false;
    bool constructing = true; // Retirement waits for fallible open preparation to finish.
    bool queued = false, retired = false, quarantined = false;
    Pair* next = nullptr;
    vfs::Node* node = nullptr; // Initial pin is broken by retirement; Files hold independent pins.
};

/** Per-open-description pin. Dup/fork aliases share counted; in-flight I/O
 * retains memory but does not postpone the last-descriptor hangup boundary. */
struct Context {
    Pair* pair = nullptr;
    vfs::Node* node = nullptr;
    vfs::Path slave_path; // Exact original namespace attachment, not an ambient name.
    bool master = false, counted = false;
};

/** Boot devpts backing and weak registry. Allocation serializes setup;
 * index protects only short publication/reference transactions. */
struct Root {
    vfs::Path path;
    vfs::Filesystem filesystem{};
    vfs::MountBinding publication;
    thread::Mutex allocation;
    SpinLock index;
    ObjectIndex pairs;
    uint64_t next_number = 0;
    Pair* retire = nullptr;
    thread::WaitQueue work;
    bool worker = false;
    Provider* provider = nullptr;
};

Root* root;

template <class T> T* make() {
    void* storage = memory::allocate(sizeof(T), alignof(T));
    return storage ? new (storage) T{} : nullptr;
}

template <class T> void destroy(T* value) {
    value->~T();
    memory::deallocate(value);
}

void release_slab(Provider& provider, Slab& slab) {
    for (unsigned i = 0; i < 2; ++i) {
        if (slab.addresses[i]) {
            const bool closed =
                slab.exposed
                    ? user::close_service_mapping(*provider.space, slab.addresses[i], &slab)
                    : user::revoke_service_mapping(*provider.space, slab.addresses[i], &slab);
            if (!closed)
                debug::panic("pty", "lost provider status slab");
        }
        if (slab.physical[i])
            memory::pages.release(slab.physical[i]);
    }
    destroy(&slab);
}

Slab* prepare_slab(Provider& provider) {
    auto* slab = make<Slab>();
    if (!slab)
        return nullptr;
    for (unsigned i = 0; i < 2; ++i) {
        const auto physical = memory::pages.allocate();
        if (physical) {
            slab->physical[i] = physical;
            __builtin_memset(reinterpret_cast<void*>(memory::direct_base + physical), 0,
                             status_page_bytes);
            const auto address =
                user::reserve_service_mapping(*provider.space, physical, status_page_bytes, slab);
            slab->addresses[i] = address;
            const unsigned permissions = i ? user::read | user::write : user::read;
            if (address && user::prepare_service_mapping_close(*provider.space, address, slab) &&
                user::activate_service_mapping(*provider.space, address, slab, permissions))
                continue;
        }
        release_slab(provider, *slab);
        return nullptr;
    }
    return slab;
}

void retain_provider(Provider& provider) {
    __atomic_add_fetch(&provider.references, 1u, __ATOMIC_RELAXED);
}

void release_provider(Provider* provider) {
    if (!provider || __atomic_sub_fetch(&provider->references, 1u, __ATOMIC_ACQ_REL))
        return;
    while (auto* slab = provider->slabs) {
        provider->slabs = slab->next;
        release_slab(*provider, *slab);
    }
    user::release_space(*provider->space);
    destroy(provider);
}

void retain_pair(Pair& pair) {
    __atomic_add_fetch(&pair.references, 1u, __ATOMIC_RELAXED);
}

void release_pair(Pair& pair) {
    bool final;
    {
        // Weak registry lookup and final release share the index lock: a
        // publisher can never resurrect a zero-reference object.
        LockedIrq guard(root->index);
        final = !__atomic_sub_fetch(&pair.references, 1u, __ATOMIC_ACQ_REL);
        if (final) {
            if (!root->pairs.remove(pair.identity))
                debug::panic("pty", "lost pair membership");
            if (!pair.slab->available) {
                pair.slab->available_next = pair.provider->available;
                pair.provider->available = pair.slab;
            }
            pair.slab->available |= uint64_t(1) << pair.slot;
        }
    }
    if (final) {
        release_provider(pair.provider);
        destroy(&pair);
    }
}

Pair& pair(Instance& tty) {
    return *static_cast<Pair*>(tty.owner);
}

Context& context(const vfs::File& file) {
    return *static_cast<Context*>(file.context);
}

void notify(Pair& pair) {
    __atomic_add_fetch(&pair.epoch, uint64_t(1), __ATOMIC_RELEASE);
    pair.changed.wake_all();
    pair.poll.notify();
}

void enqueue(Pair& pair) {
    {
        LockedIrq guard(root->index);
        if (pair.queued || pair.retired)
            return;
        pair.queued = true;
        retain_pair(pair); // Prepaid work item owns its lifetime.
        pair.next = root->retire;
        root->retire = &pair;
    }
    root->work.wake_one();
}

void close_master(Pair& pair) {
    bool schedule;
    {
        LockedIrq guard(pair.state);
        __atomic_store_n(&pair.closed, true, __ATOMIC_RELEASE);
        schedule = !pair.constructing;
    }
    direct::bindings.invalidate_matching(
        [](const vfs::File& file, const void* owner) { return endpoint(file) == owner; },
        &pair.tty);
    notify(pair);
    if (schedule)
        enqueue(pair);
}

/// The creator owns the initial reference while preparing an unpublished file.
/// Provider death can close admission, but must not race node/context setup.
struct Construction {
    Pair& pair;

    ~Construction() {
        bool closed;
        {
            LockedIrq guard(pair.state);
            pair.constructing = false;
            closed = pair.closed;
        }
        if (closed)
            enqueue(pair);
    }
};

void worker(void*) {
    for (;;) {
        root->work.wait(
            [](void*) { return __atomic_load_n(&root->retire, __ATOMIC_ACQUIRE) != nullptr; },
            nullptr);
        Pair* target;
        {
            LockedIrq guard(root->index);
            target = root->retire;
            if (!target)
                continue;
            root->retire = target->next;
            target->next = nullptr;
            target->retired = true;
        }
        bool retain_quota = false;
        {
            Transition transition(target->tty, false);
            direct::bindings.withdraw_matching(
                [](const vfs::File& file, const void* owner) { return endpoint(file) == owner; },
                &target->tty);
            user::terminal_disconnect(target->tty.authority);
            tunix_terminal_message message{};
            message.operation = TU_TERMINAL_DESTROY;
            const auto result = call(target->tty, message);
            if (result < 0) {
                LockedIrq guard(root->index);
                // An uncertain live worker may retain this status slot. Keep
                // its pair and status slot until exact provider death, never reuse
                // the slot merely because its namespace name was removed.
                retain_quota = service::active_incarnation(target->incarnation);
                target->quarantined = retain_quota;
                if (retain_quota)
                    retain_pair(*target); // Quarantine owns a separate pin.
            }
        }
        // Unlink outside authority admission; retained dentries still pin this pair.
        vfs::namespace_unlink(root->path, target->name);
        vfs::release(target->node); // Break the node/pair construction cycle exactly once.
        release_pair(*target);      // Work pin survives concurrent quarantine release.
    }
}

void closed(vfs::File& file) {
    if (!file.context)
        return;
    auto& ctx = context(file);
    if (!ctx.counted)
        return;
    ctx.counted = false;
    if (ctx.master)
        close_master(*ctx.pair);
    else {
        bool last;
        {
            LockedIrq guard(ctx.pair->state);
            last = !__atomic_sub_fetch(&ctx.pair->slaves, 1u, __ATOMIC_ACQ_REL);
        }
        if (last) {
            // Master authority does not depend on a slave being open. Keep its
            // read offers intact so accepted tail output drains; an empty direct
            // read falls back to mediated EIO when the last slave is gone.
            notify(*ctx.pair);
        }
    }
}

void release_file(vfs::File& file) {
    if (!file.context)
        return;
    closed(file); // Also rolls back an unpublished prepared open.
    auto* ctx = &context(file);
    file.context = nullptr;
    vfs::release(ctx->node);
    release_pair(*ctx->pair);
    destroy(ctx);
}

long prepare_slave(vfs::File& file, unsigned, const security::Credentials&) {
    auto* owner = reinterpret_cast<Pair*>(const_cast<uint8_t*>(file.node->data));
    auto* ctx = make<Context>();
    if (!ctx)
        return -TU_ENOMEM;
    bool admitted;
    {
        LockedIrq guard(owner->state);
        admitted = !owner->closed && !owner->locked;
        if (admitted) {
            __atomic_add_fetch(&owner->slaves, 1u, __ATOMIC_RELEASE);
            __atomic_store_n(&owner->ever_slave, true, __ATOMIC_RELEASE);
        }
    }
    if (!admitted) {
        destroy(ctx);
        return -TU_EIO;
    }
    ctx->pair = owner;
    retain_pair(*owner);
    ctx->node = file.node;
    vfs::retain(*ctx->node);
    ctx->counted = true;
    file.context = ctx;
    notify(*owner);
    return 0;
}

void opened(vfs::File& file, unsigned flags) {
    if (!(flags & TU_O_NOCTTY)) {
        auto& tty = *endpoint(file);
        Transition transition(tty);
        if (!__atomic_load_n(&pair(tty).closed, __ATOMIC_ACQUIRE))
            user::terminal_acquire(tty.authority, false);
    }
}

long prepare_master(vfs::File& file, unsigned flags, const security::Credentials& credentials) {
    if ((flags & TU_O_ACCMODE) != TU_O_RDWR || (flags & (TU_O_APPEND | TU_O_SYNC)))
        return -TU_EINVAL;
    auto* task = user::current_task();
    if (!task)
        return -TU_EPERM;
    // Resolve the factory's devpts attachment before creating any node. Peer
    // derivation subsequently uses this retained tree, never a later pathname.
    vfs::Path original_root;
    auto base = file.entry.within(file.entry->parent);
    if (auto error = vfs::resolve(base, "pts", original_root, &credentials, false, true,
                                  task->process->filesystem->mounts))
        return error;
    if (original_root->node != root->path->node)
        return -TU_EACCES;
    const auto restrictions = vfs::mount_restrictions(original_root);
    if (restrictions & vfs::mount_nodev)
        return -TU_EACCES;
    if (restrictions & vfs::mount_readonly)
        return -TU_EROFS;

    // Serialize allocation and lazy worker start, never endpoint I/O.
    if (!root->allocation.lock())
        return -TU_EIO;

    struct Unlock {
        ~Unlock() {
            root->allocation.unlock();
        }
    } unlock;

    if (!root->worker) {
        if (!thread::create(worker, nullptr))
            return -TU_ENOMEM;
        root->worker = true;
    }
    auto* owner = make<Pair>();
    if (!owner)
        return -TU_ENOMEM;
    owner->tty.owner = owner;
    owner->tty.retain_owner = [](void* p) { retain_pair(*static_cast<Pair*>(p)); };
    owner->tty.release_owner = [](void* p) { release_pair(*static_cast<Pair*>(p)); };
    Provider* provider;
    bool need_slab = false;
    long admission = 0;
    {
        LockedIrq guard(root->index);
        provider = root->provider;
        if (!provider)
            admission = -TU_EIO;
        else if (root->pairs.count() >= tuning::get(tuning::pty_max))
            admission = -TU_ENOSPC;
        else if (root->next_number > UINT32_MAX)
            admission = -TU_EOVERFLOW;
        if (!admission) {
            retain_provider(*provider);
            need_slab = !provider->available;
        }
    }
    if (admission) {
        destroy(owner);
        return admission;
    }
    auto* prepared = need_slab ? prepare_slab(*provider) : nullptr;
    {
        LockedIrq guard(root->index);
        if (root->provider != provider || !service::active_incarnation(provider->incarnation))
            admission = -TU_EIO;
        else if (root->pairs.count() >= tuning::get(tuning::pty_max))
            admission = -TU_ENOSPC;
        else if (!provider->available && !prepared)
            admission = -TU_ENOMEM;
        if (!admission) {
            if (!provider->available) {
                prepared->next = provider->slabs;
                provider->slabs = provider->available = prepared;
                prepared = nullptr;
            }
            auto* slab = provider->available;
            owner->slot = __builtin_ctzll(slab->available);
            slab->available &= slab->available - 1;
            if (!slab->available) {
                provider->available = slab->available_next;
                slab->available_next = nullptr;
            }
            slab->exposed = true;
            owner->number = uint32_t(root->next_number++);
            owner->uid = credentials.user.real;
            owner->gid = credentials.group.real;
            owner->slab = slab;
            owner->provider = provider; // Transfer the admission pin to this pair.
            owner->incarnation = provider->incarnation;
            auto value = owner->number;
            char reversed[11];
            unsigned digits = 0;
            do {
                reversed[digits++] = char('0' + value % 10);
                value /= 10;
            } while (value);
            for (unsigned i = 0; i < digits; ++i)
                owner->name[i] = reversed[digits - i - 1];
            __builtin_memcpy(owner->display_name, "pts/", 4);
            __builtin_memcpy(owner->display_name + 4, owner->name, digits);
            owner->tty.authority = {
                nullptr, nullptr, 1, uint64_t(owner->number) + 2, owner->display_name, &owner->tty};
            if (!root->pairs.insert(owner->identity, owner->tty.authority.device_id, owner))
                debug::panic("pty", "duplicate pair identity");
        }
    }
    if (prepared)
        release_slab(*provider, *prepared);
    if (admission) {
        release_provider(provider);
        destroy(owner);
        return admission;
    }
    auto* ctx = make<Context>();
    if (!ctx) {
        release_pair(*owner);
        return -TU_ENOMEM;
    }
    ctx->pair = owner; // Initial pair reference transfers to the master context.
    ctx->master = ctx->counted = true;
    file.context = ctx;
    Construction construction{*owner};
    if (__atomic_load_n(&owner->closed, __ATOMIC_ACQUIRE))
        return -TU_EIO;
    uint64_t generation;
    auto* space = service::pin_owner(generation);
    if (!space)
        return -TU_EIO;
    user::release_space(*space);
    if (owner->incarnation != generation)
        return -TU_EAGAIN;
    owner->slab->statuses()[owner->slot] = {};
    auto& watch = owner->slab->watches()[owner->slot];
    watch = {};
    __atomic_store_n(&watch.identity, owner->tty.authority.device_id, __ATOMIC_RELEASE);
    owner->poll.waiter_counter(&watch.waiters);
    auto* node = make<vfs::Node>();
    if (!node)
        return -TU_ENOMEM;
    *node = {root->path->node->mount,
             uint64_t(owner->number) + 2,
             TU_S_IFCHR,
             (uint64_t(136) << 32) | owner->number,
             reinterpret_cast<const uint8_t*>(owner),
             0,
             &slave_operations};
    node->metadata_lock = &owner->metadata;
    node->destroy = [](vfs::Node* node) {
        auto* owner = reinterpret_cast<Pair*>(const_cast<uint8_t*>(node->data));
        {
            LockedIrq guard(owner->state);
            owner->node = nullptr;
        }
        destroy(node);
        release_pair(*owner);
    };
    retain_pair(*owner);
    vfs::retain(*node->mount);
    owner->node = node;
    ctx->node = node;
    vfs::retain(*node); // Initial pin stays with the pair until retirement.
    vfs::Path created;
    if (auto error = vfs::namespace_link(root->path, owner->name, *node, &created))
        return error;
    ctx->slave_path = original_root.within(created.get());
    tunix_terminal_message message{};
    message.operation = TU_TERMINAL_CREATE;
    const auto offset = owner->slot * sizeof(tunix_pty_watch);
    const tunix_pty_records records{owner->slab->addresses[0] + offset,
                                    owner->slab->addresses[1] + offset};
    message.size = sizeof(records);
    __builtin_memcpy(message.data, &records, sizeof(records));
    return call(owner->tty, message);
}

long attributes(vfs::Node& node, const vfs::Attributes& requested) {
    if (node.operations != &slave_operations || !node.data)
        return -TU_ENOTSUP;
    if (requested.fields & ~(vfs::Attributes::mode_bit | vfs::Attributes::owner_bit))
        return -TU_ENOTSUP;
    auto& owner = *reinterpret_cast<Pair*>(const_cast<uint8_t*>(node.data));
    if (!owner.metadata.lock())
        return -TU_EIO;
    {
        LockedIrq guard(owner.state);
        if (requested.fields & vfs::Attributes::mode_bit)
            node.mode = TU_S_IFCHR | (requested.mode & 07777);
        if (requested.fields & vfs::Attributes::owner_bit) {
            if (requested.uid != UINT32_MAX)
                node.uid = requested.uid;
            if (requested.gid != UINT32_MAX)
                node.gid = requested.gid;
            node.mode &= ~06000u;
        }
    }
    owner.metadata.unlock();
    return 0;
}

constexpr vfs::Mutations metadata_operations{nullptr, nullptr, nullptr, nullptr, attributes};

unsigned readiness(vfs::File& file) {
    auto& ctx = context(file);
    auto& owner = *ctx.pair;
    const bool dead = __atomic_load_n(&owner.closed, __ATOMIC_ACQUIRE) || !service::online();
    unsigned ready =
        (__atomic_load_n(&owner.slab->statuses()[owner.slot].readable, __ATOMIC_ACQUIRE) >>
         (ctx.master ? 4 : 0)) &
        5u;
    if (dead)
        return TU_POLLIN | TU_POLLOUT | TU_POLLHUP | TU_POLLERR;
    if (!ctx.master && user::terminal_hung_up(owner.tty.authority))
        return TU_POLLHUP;
    if (ctx.master && __atomic_load_n(&owner.ever_slave, __ATOMIC_ACQUIRE) &&
        !__atomic_load_n(&owner.slaves, __ATOMIC_ACQUIRE))
        ready |= TU_POLLHUP | TU_POLLIN;
    const auto mode = __atomic_load_n(&file.flags, __ATOMIC_ACQUIRE) & TU_O_ACCMODE;
    return ready & ((mode != TU_O_WRONLY ? TU_POLLIN : 0) | (mode != TU_O_RDONLY ? TU_POLLOUT : 0) |
                    TU_POLLHUP | TU_POLLERR);
}

long io(vfs::File& file, vfs::Transfer& transfer, size_t bytes, bool writing) {
    if (!bytes)
        return 0;
    auto& ctx = context(file);
    auto& owner = *ctx.pair;
    const bool nonblock = __atomic_load_n(&file.flags, __ATOMIC_ACQUIRE) & TU_O_NONBLOCK;
    size_t done = 0;
    while (done < bytes) {
        unsigned token;
        if (!owner.tty.gate.lock_shared(token))
            return -TU_EIO;
        const auto epoch = __atomic_load_n(&owner.epoch, __ATOMIC_ACQUIRE);
        auto& watch = owner.slab->watches()[owner.slot];

        struct Observed {
            uint32_t& count;

            explicit Observed(uint32_t& value) : count(value) {
                __atomic_add_fetch(&count, 1u, __ATOMIC_SEQ_CST);
            }

            ~Observed() {
                __atomic_sub_fetch(&count, 1u, __ATOMIC_RELEASE);
            }
        } observed(watch.waiters);

        long result;
        if (__atomic_load_n(&owner.closed, __ATOMIC_ACQUIRE)) {
            result = writing || ctx.master ? -TU_EIO : 0;
        } else if (!ctx.master &&
                   (result = user::terminal_access(
                        owner.tty.authority,
                        writing ? user::TerminalAccess::write : user::TerminalAccess::read,
                        !writing || (__atomic_load_n(&owner.slab->statuses()[owner.slot].lflag,
                                                     __ATOMIC_ACQUIRE) &
                                     TU_TOSTOP)))) {
            // Access check may queue SIGTTIN/SIGTTOU; never wait under this gate.
        } else {
            tunix_terminal_message message{};
            message.operation = writing ? TU_TERMINAL_WRITE : TU_TERMINAL_READ;
            message.peer = ctx.master;
            message.size =
                bytes - done < TU_TERMINAL_TRANSFER ? bytes - done : size_t(TU_TERMINAL_TRANSFER);
            if (writing && !transfer.in(transfer.context, done, message.data, message.size))
                result = -TU_EFAULT;
            else {
                result = call(owner.tty, message);
                if (result > long(message.size))
                    result = -TU_EIO;
                if (!writing && result >= 0) {
                    const bool copied =
                        !result || transfer.out(transfer.context, done, message.data, result);
                    tunix_terminal_message ack{};
                    ack.operation = TU_TERMINAL_ACK;
                    ack.peer = ctx.master;
                    ack.token = message.token;
                    ack.argument = copied;
                    call(owner.tty, ack);
                    if (!copied)
                        result = -TU_EFAULT;
                    else if (!result && message.argument && nonblock)
                        result = -TU_EAGAIN;
                }
                if (!writing && result == -TU_EAGAIN && ctx.master &&
                    __atomic_load_n(&owner.ever_slave, __ATOMIC_ACQUIRE) &&
                    !__atomic_load_n(&owner.slaves, __ATOMIC_ACQUIRE))
                    result = -TU_EIO;
            }
        }
        owner.tty.gate.unlock_shared(token);
        if (result > 0) {
            done += size_t(result);
            if (!writing)
                return long(done);
        } else if (result != -TU_EAGAIN || nonblock)
            return done ? long(done) : result;
        else {
            struct Wait {
                Pair* pair;
                uint64_t epoch;
            } wait{&owner, epoch};

            user::InterruptWait registration(owner.changed);
            const auto waited = owner.changed.wait(
                [](void* p) {
                    const auto& w = *static_cast<Wait*>(p);
                    return __atomic_load_n(&w.pair->epoch, __ATOMIC_ACQUIRE) != w.epoch ||
                           __atomic_load_n(&w.pair->closed, __ATOMIC_ACQUIRE) || !service::online();
                },
                &wait, UINT64_MAX, true);
            if (waited == thread::WaitResult::interrupted)
                return done ? long(done) : -TU_EINTR;
        }
    }
    return long(done);
}

long ioctl(vfs::File& file, uint64_t command, vfs::Transfer& transfer, uint64_t argument) {
    auto& ctx = context(file);
    auto& owner = *ctx.pair;
    if (command == TU_PTY_INFO) {
        tunix_pty_info info{};
        if (!owner.metadata.lock())
            return -TU_EIO;
        info = {1,
                sizeof(info),
                owner.number,
                unsigned(ctx.master),
                unsigned(owner.locked),
                owner.node->uid,
                owner.node->gid,
                0,
                owner.tty.authority.device_id};
        owner.metadata.unlock();
        return transfer.out(transfer.context, 0, &info, sizeof(info)) ? 0 : -TU_EFAULT;
    }
    if (__atomic_load_n(&owner.closed, __ATOMIC_ACQUIRE))
        return -TU_EIO;
    if (command == TU_PTY_GRANT || command == TU_PTY_LOCK) {
        if (!ctx.master)
            return -TU_ENOTTY;
        int locked = 0;
        if (command == TU_PTY_LOCK && !transfer.in(transfer.context, 0, &locked, sizeof(locked)))
            return -TU_EFAULT;
        if (locked != 0 && locked != 1)
            return -TU_EINVAL;
        if (command == TU_PTY_GRANT &&
            (vfs::mount_restrictions(ctx.slave_path) & vfs::mount_readonly))
            return -TU_EROFS;
        const auto credentials = user::credentials(*user::current_task()->process);
        if (!owner.metadata.lock())
            return -TU_EIO;
        {
            LockedIrq guard(owner.state);
            if (owner.closed) {
                owner.metadata.unlock();
                return -TU_EIO;
            }
            if (command == TU_PTY_GRANT) {
                owner.node->uid = credentials.user.real;
                owner.node->gid = credentials.group.real;
                owner.node->mode = TU_S_IFCHR | 0600;
                owner.granted = true;
            } else if (!locked && !owner.granted) {
                owner.metadata.unlock();
                return -TU_EPERM;
            } else
                __atomic_store_n(&owner.locked, bool(locked), __ATOMIC_RELEASE);
        }
        owner.metadata.unlock();
        return 0;
    }
    return terminal::ioctl(owner.tty, command, transfer, argument, ctx.master);
}
}

constexpr vfs::Operations master_operations{
    .read = [](vfs::File& f, vfs::Transfer& t, size_t n) { return io(f, t, n, false); },
    .write = [](vfs::File& f, vfs::Transfer& t, size_t n) { return io(f, t, n, true); },
    .ioctl = ioctl,
    .release = release_file,
    .ready = readiness,
    .source = [](vfs::File& f) { return &context(f).pair->poll; },
    .close_last = closed,
    .open_unlocked = prepare_master};
constexpr vfs::Operations slave_operations{.read = master_operations.read,
                                           .write = master_operations.write,
                                           .ioctl = ioctl,
                                           .release = release_file,
                                           .ready = readiness,
                                           .source = master_operations.source,
                                           .close_last = closed,
                                           .opened = opened,
                                           .open_unlocked = prepare_slave};

bool initialize(const vfs::Path& covered) {
    root = make<Root>();
    if (!root)
        return false;
    root->path = vfs::namespace_root(0x707479);
    if (!root->path)
        return false;
    auto& mount = *root->path->node->mount;
    root->filesystem = *mount.filesystem;
    root->filesystem.name = "devpts";
    root->filesystem.mutations = &metadata_operations;
    mount.filesystem = &root->filesystem;
    mount.read_only = false;
    return !root->publication.attach(covered, root->path);
}

bool provider_ready() {
    if (!root)
        return false;
    LockedIrq guard(root->index);
    return root->provider != nullptr;
}

size_t retained_pairs() {
    if (!root)
        return 0;
    LockedIrq guard(root->index);
    return root->pairs.count();
}

long register_provider(user::Process& process) {
    uint64_t generation;
    auto* space = service::pin_owner(generation);
    if (!space)
        return -TU_EIO;
    if (space != process.space) {
        user::release_space(*space);
        return -TU_EPERM;
    }
    auto* provider = make<Provider>();
    if (!provider) {
        user::release_space(*space);
        return -TU_ENOMEM;
    }
    provider->space = space;
    provider->incarnation = generation;
    Provider* retired = nullptr;
    long result = 0;
    {
        // Broker disconnect drops its lock before provider_lost takes the index.
        LockedIrq guard(root->index);
        if (!service::active_incarnation(generation))
            result = -TU_EIO;
        else if (root->provider && root->provider->incarnation == generation)
            result = -TU_EBUSY;
        else {
            retired = root->provider;
            root->provider = provider;
        }
    }
    release_provider(result ? provider : retired);
    return result;
}

bool matches(const vfs::File& file) {
    return file.operations == &master_operations || file.operations == &slave_operations;
}

Instance* endpoint(const vfs::File& file) {
    return matches(file) && file.context ? &context(file).pair->tty : nullptr;
}

bool master(const vfs::File& file) {
    return matches(file) && file.context && context(file).master;
}

long open_alias(vfs::File& file, unsigned flags, Instance& tty) {
    if (&tty == &console())
        return -TU_ENXIO;
    auto& owner = pair(tty);
    file.operations = &slave_operations;
    // The alias retains its attachment policy; the context pins the actual inode.
    // A live master owns the initial node pin, so checking closed under state
    // precedes deriving another inode pin. Retired aliases cannot resurrect it.
    vfs::Node* node;
    {
        LockedIrq guard(owner.state);
        if (owner.closed || !owner.node)
            return -TU_EIO;
        node = owner.node;
        vfs::retain(*node);
    }
    file.node = node;
    const auto error =
        prepare_slave(file, flags, user::credentials(*user::current_task()->process));
    vfs::release(node);
    if (error)
        file.node = file.entry->node;
    return error;
}

long open_peer(vfs::File& file, unsigned flags, uint64_t rights) {
    if (!master(file))
        return -TU_ENOTTY;
    constexpr unsigned allowed = TU_O_ACCMODE | TU_O_NOCTTY | TU_O_NONBLOCK | TU_O_CLOEXEC;
    const auto mode = flags & TU_O_ACCMODE;
    if ((flags & ~allowed) || mode == TU_O_ACCMODE)
        return -TU_EINVAL;
    const auto data = (mode != TU_O_WRONLY ? uint64_t(TU_RIGHT_READ) : 0) |
                      (mode != TU_O_RDONLY ? uint64_t(TU_RIGHT_WRITE) : 0);
    if ((rights & data) != data)
        return -TU_EPERM;
    auto& original = context(file);
    if (vfs::mount_restrictions(original.slave_path) & vfs::mount_nodev)
        return -TU_EACCES;
    auto& process = *user::current_task()->process;
    const auto credentials = user::credentials(process);
    if (!vfs::permitted(*original.node, credentials,
                        (mode != TU_O_WRONLY ? 4 : 0) | (mode != TU_O_RDONLY ? 2 : 0)))
        return -TU_EACCES;
    vfs::Reservation reservation;
    if (auto error = vfs::reserve_descriptors(*process.files, 1, reservation))
        return error;
    auto* peer = make<vfs::File>();
    long result = -TU_ENOMEM;
    if (peer) {
        peer->entry = original.slave_path;
        peer->node = original.node;
        peer->operations = &slave_operations;
        peer->flags = flags & (TU_O_ACCMODE | TU_O_NONBLOCK);
        result = prepare_slave(*peer, flags, credentials);
        const vfs::Descriptor description{peer, rights & ~uint64_t(TU_RIGHT_PTY_PEER),
                                          bool(flags & TU_O_CLOEXEC)};
        const auto fd = reservation.slots()[0];
        if (!result && !vfs::commit_descriptors(*process.files, reservation, &description, &file))
            result = -TU_EBADF;
        if (!result) {
            opened(*peer, flags);
            result = fd;
        }
        vfs::put(peer);
    }
    if (reservation.count)
        vfs::cancel_descriptors(*process.files, reservation);
    return result;
}

bool eligible(const vfs::File& file) {
    auto* tty = endpoint(file);
    if (!tty)
        return false;
    auto& owner = pair(*tty);
    if (__atomic_load_n(&owner.closed, __ATOMIC_ACQUIRE))
        return false;
    return master(file) || user::terminal_direct_allowed(tty->authority);
}

user::Space* pin_owner(vfs::File& file, uint64_t& generation) {
    auto* space = service::pin_owner(generation);
    if (space && generation != pair(*endpoint(file)).incarnation) {
        user::release_space(*space);
        return nullptr;
    }
    return space;
}

bool activate(vfs::File& file, uint64_t generation, uint32_t* open) {
    auto& owner = pair(*endpoint(file));
    LockedIrq guard(owner.state);
    return !owner.closed && service::activate_direct(generation, open);
}

void address(const vfs::File& file, tunix_terminal_message& message) {
    if (auto* tty = endpoint(file)) {
        message.terminal = tty->authority.device_id;
        message.peer = master(file);
    }
}

long call(Instance& tty, tunix_terminal_message& message) {
    message.terminal = tty.authority.device_id;
    return service::call(message, pair(tty).incarnation);
}

static Pair* pin_pair(uint64_t identity) {
    LockedIrq guard(root->index);
    const auto* record = root->pairs.find(identity);
    auto* pair = record ? static_cast<Pair*>(record->object) : nullptr;
    if (pair)
        retain_pair(*pair);
    return pair;
}

void publish(const tunix_terminal_message& message) {
    auto* target = pin_pair(message.terminal);
    if (!target)
        return;
    // The owner already filters state transitions against its shared status.
    // Copied EAGAIN replies must not wake their own wait.
    if (!message.id || message.result >= 0)
        notify(*target);
    release_pair(*target);
}

void provider_lost(uint64_t generation) {
    if (!root)
        return;
    Provider* retired = nullptr;
    uint64_t end;
    {
        LockedIrq guard(root->index);
        if (root->provider && root->provider->incarnation == generation) {
            retired = root->provider;
            root->provider = nullptr;
        }
        end = root->next_number + 2;
    }
    // Identity never recycles. The provider has disconnected, so admissions
    // cannot insert another pair in this incarnation behind the cursor.
    uint64_t next = 0;
    for (;;) {
        Pair* target;
        bool abandoned = false;
        {
            LockedIrq guard(root->index);
            const auto* record = root->pairs.lower_bound(next);
            if (!record || record->key >= end)
                break;
            next = uint64_t(record->key) + 1;
            target = static_cast<Pair*>(record->object);
            if (target->incarnation != generation)
                continue;
            if (target->quarantined) {
                target->quarantined = false;
                abandoned = true; // Consume the quarantine's owning reference.
            } else if (target->retired)
                continue;
            else
                retain_pair(*target);
        }
        if (!abandoned)
            close_master(*target);
        release_pair(*target);
    }
    release_provider(retired);
}

void signal(uint64_t identity, int signo) {
    auto* target = pin_pair(identity);
    if (!target)
        return;
    user::terminal_signal(target->tty.authority, signo);
    release_pair(*target);
}

void changed(Instance& tty) {
    notify(pair(tty));
}

void reset(Instance& tty) {
    tunix_terminal_message message{};
    message.operation = TU_TERMINAL_RESET;
    call(tty, message);
    notify(pair(tty));
}
}
