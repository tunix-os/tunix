#include <kernel/compatibility.hpp>
#include <kernel/cap_profile.hpp>
#include <kernel/servicefs.hpp>
#include <kernel/ipc.hpp>
#include <kernel/heap.hpp>
#include <kernel/clock.hpp>
#include "../proc/user_internal.hpp"
#include <tunix/compatibility.h>
#include <tunix/service.h>
#include <new>

namespace kernel::compatibility {
namespace {
constexpr unsigned families = 4;

struct Family {
    uint64_t identity = 0;
    servicefs::Instance* trees[2]{};
};

// Serializes provider ownership and the four publication families. VFS open
// preparation drops its topology leases before enqueueing service work, so this
// broker may retire attachments without a topology -> broker lock inversion.
thread::Mutex gate;
thread::WaitQueue requests;
uint64_t generation, next_identity = 1;
unsigned staging_replies;

struct ReplyBuffer {
    void* data = nullptr;
    bool held = false;

    bool reserve() {
        auto used = __atomic_load_n(&staging_replies, __ATOMIC_RELAXED);
        do {
            if (used == servicefs::max_pending)
                return false;
        } while (!__atomic_compare_exchange_n(&staging_replies, &used, used + 1, false,
                                              __ATOMIC_ACQ_REL, __ATOMIC_RELAXED));
        held = true;
        return true;
    }

    ~ReplyBuffer() {
        memory::deallocate(data);
        if (held)
            __atomic_sub_fetch(&staging_replies, 1u, __ATOMIC_RELEASE);
    }
};

int32_t owner_pid;
uint64_t owner_incarnation, owner_image;
Family views[families];

struct Guard {
    Guard() {
        if (!gate.lock())
            debug::panic("compatibility", "invalid broker context");
    }

    ~Guard() {
        gate.unlock();
    }
};

struct ProviderPin {
    user::Process* process = nullptr;

    ~ProviderPin() {
        if (process)
            user::put(*process);
    }
};

// This charge follows the backing, not the namespace or provider's runnable
// lifetime. Retained snapshots therefore cannot become unaccounted after exit.
struct Lifetime {
    user::Process* process;
    service_instance::Charge charge;
};

void notify(void*) {
    __atomic_add_fetch(&generation, uint64_t(1), __ATOMIC_RELEASE);
    requests.wake_all();
}

void finalize(void* pointer) {
    auto* lifetime = static_cast<Lifetime*>(pointer);
    auto* process = lifetime->process;
    user::service_release_charge(lifetime->charge);
    lifetime->~Lifetime();
    memory::deallocate(lifetime);
    user::put(*process);
}

bool owns(user::Process& p) {
    return owner_pid == p.pid && owner_incarnation == p.incarnation &&
           owner_image == __atomic_load_n(&p.image_epoch, __ATOMIC_ACQUIRE);
}

void close(Family& family) {
    for (auto*& tree : family.trees) {
        if (!tree)
            continue;
        servicefs::retire(*tree);
        servicefs::release(tree);
        tree = nullptr;
    }
    family.identity = 0;
}

void close_all() {
    owner_pid = 0;
    owner_incarnation = owner_image = 0;
    for (auto& family : views)
        close(family);
    notify(nullptr);
}

void prune() {
    for (auto& family : views)
        if (family.identity && !servicefs::attached(*family.trees[0]) &&
            !servicefs::attached(*family.trees[1]))
            close(family);
}

constexpr servicefs::Entry proc[]{{0, 0, "proc"},
                                  {0, TU_COMPAT_CPUINFO, "cpuinfo"},
                                  {0, TU_COMPAT_STAT, "stat"},
                                  {0, TU_COMPAT_UPTIME, "uptime"},
                                  {0, 0, "sys"},
                                  {4, 0, "kernel"},
                                  {5, TU_COMPAT_OSTYPE, "ostype"}};
constexpr servicefs::Entry sys[]{{0, 0, "sys"},
                                 {0, 0, "devices"},
                                 {1, 0, "system"},
                                 {2, 0, "cpu"},
                                 {3, TU_COMPAT_CPU_ONLINE, "online"},
                                 {3, TU_COMPAT_CPU_PRESENT, "present"},
                                 {3, TU_COMPAT_CPU_PRESENT, "possible"}};

servicefs::Instance* create(user::Process& provider, unsigned kind) {
    auto* storage = memory::allocate(sizeof(Lifetime), alignof(Lifetime));
    if (!storage)
        return nullptr;
    auto* lifetime = new (storage) Lifetime{&provider, {}};
    if (!user::service_publication_charge(provider, lifetime->charge)) {
        lifetime->~Lifetime();
        memory::deallocate(lifetime);
        return nullptr;
    }
    user::retain(provider);
    const auto* manifest = kind ? sys : proc;
    const unsigned count = kind ? sizeof(sys) / sizeof(sys[0]) : sizeof(proc) / sizeof(proc[0]);
    auto* instance = servicefs::create(manifest, count, 0x434f4d50 + kind);
    if (!instance) {
        finalize(lifetime);
        return nullptr;
    }
    servicefs::configure(*instance, lifetime, notify, finalize);
    return instance;
}
}

uint64_t incarnation() {
    Guard guard;
    return owner_incarnation;
}

long populate(int scope, user::FsContext& context, uint64_t& transaction) {
    transaction = 0;
    ProviderPin provider;
    if (scope == TU_CAP_PROFILE_SCOPE) {
        auto& caller = *user::current_task()->process;
        const auto* grant = caller.space->cap_generation;
        Guard guard;
        if (!grant || !(grant->spec.service_flags & TU_CAP_COMPAT_VIEW) ||
            !grant->admits(user::credentials(caller).user.effective) ||
            !owner_incarnation || caller.space->cap_compatibility != owner_incarnation)
            return -TU_EPERM;
        provider.process = user::lookup(owner_pid);
        if (!provider.process || !owns(*provider.process))
            return -TU_ECONNREFUSED;
    } else {
        // A provider directory may survive a credential change or FD transfer.
        // Only root may use that route; other callers need a live image-bound grant.
        if (user::credentials(*user::current_task()->process).user.effective)
            return -TU_EPERM;
        if (auto error = ipc::service_provider(scope, TU_ROLE_COMPATIBILITY, provider.process))
            return error;
    }
    vfs::Path targets[2];
    const char* names[]{"/proc", "/sys"};
    for (unsigned i = 0; i < 2; ++i)
        if (auto error = vfs::namespace_resolve(*context.mounts, context.root, names[i], targets[i],
                                                nullptr, false, false))
            return error;
    Guard guard;
    if (!owns(*provider.process) ||
        user::active_service_role(*provider.process) != service_image::Role::compatibility)
        return -TU_ECONNREFUSED;
    // Nested opt-in replaces only this unpublished private clone's previous
    // compatibility attachments. No source namespace or foreign provider changes.
    for (unsigned i = 0; i < 2; ++i) {
        bool ours = false;
        for (auto& existing : views)
            if (existing.identity && servicefs::owns_root(*existing.trees[i], targets[i]))
                ours = true;
        if (ours) {
            if (auto error = vfs::namespace_detach(*context.mounts, targets[i]))
                return error;
            targets[i] = {};
            if (auto error = vfs::namespace_resolve(*context.mounts, context.root, names[i],
                                                    targets[i], nullptr, false, false))
                return error;
        }
    }
    prune();
    Family* family = nullptr;
    for (auto& candidate : views)
        if (!candidate.identity) {
            family = &candidate;
            break;
        }
    if (!family || next_identity >= UINT64_MAX / 2)
        return -TU_ENOSPC;
    family->identity = next_identity++;
    long error = 0;
    for (unsigned i = 0; i < 2; ++i) {
        family->trees[i] = create(*provider.process, i);
        if (!family->trees[i]) {
            error = -TU_ENOMEM;
            break;
        }
        error = servicefs::publish(*family->trees[i], *context.mounts, targets[i]);
        if (error)
            break;
    }
    if (error) {
        close(*family);
        return error;
    }
    transaction = family->identity;
    notify(nullptr);
    return 0;
}

void cancel(uint64_t identity) {
    if (!identity)
        return;
    Guard guard;
    for (auto& family : views)
        if (family.identity == identity) {
            close(family);
            break;
        }
}

void retire(user::Process& process) {
    Guard guard;
    if (owns(process))
        close_all();
}

long control(unsigned operation, uintptr_t address) {
    auto& process = *user::current_task()->process;
    if (user::active_service_role(process) != service_image::Role::compatibility)
        return -TU_EPERM;
    if (operation > TU_COMPAT_REPLY || (operation == TU_COMPAT_ENROLL && address))
        return -TU_EINVAL;
    if (operation == TU_COMPAT_ENROLL) {
        Guard guard;
        if (user::active_service_role(process) != service_image::Role::compatibility)
            return -TU_EPERM;
        if (owner_pid && !owns(process)) {
            ProviderPin previous;
            previous.process = user::lookup(owner_pid);
            if (previous.process && owns(*previous.process) &&
                user::active_service_role(*previous.process) == service_image::Role::compatibility)
                return -TU_EBUSY;
            close_all();
        }
        owner_pid = process.pid;
        owner_incarnation = process.incarnation;
        owner_image = process.image_epoch;
        return 0;
    }
    if (operation == TU_COMPAT_REPLY) {
        tunix_compat_reply reply;
        if (!user::copy_from(*process.space, &reply, address, sizeof(reply)))
            return -TU_EFAULT;
        if (reply.reserved || reply.bytes > servicefs::max_bytes || reply.error > 0 ||
            reply.error < -4095 || (reply.error && reply.bytes))
            return -TU_EINVAL;
        ReplyBuffer buffer;
        if (!buffer.reserve())
            return -TU_EAGAIN;
        buffer.data = reply.bytes ? memory::allocate(reply.bytes, alignof(uint64_t)) : nullptr;
        auto* data = buffer.data;
        if (reply.bytes && !data)
            return -TU_ENOMEM;
        if (reply.bytes && !user::copy_from(*process.space, data, reply.data, reply.bytes)) {
            return -TU_EFAULT;
        }
        long result = -TU_EIO;
        {
            Guard guard;
            if (owns(process))
                for (auto& family : views) {
                    for (unsigned i = 0; i < 2; ++i) {
                        if (!family.identity || reply.instance != family.identity * 2 + i)
                            continue;
                        result = servicefs::reply(*family.trees[i], reply.request, data,
                                                  reply.bytes, reply.error);
                    }
                }
        }
        return result;
    }
    const auto deadline = clock::now() + 20000000; // Bound stop-pipe responsiveness/pruning.
    for (;;) {
        uint64_t observed;
        {
            Guard guard;
            if (!owns(process))
                return -TU_EIO;
            prune();
            observed = __atomic_load_n(&generation, __ATOMIC_ACQUIRE);
            for (auto& family : views) {
                if (!family.identity)
                    continue;
                for (unsigned i = 0; i < 2; ++i) {
                    servicefs::Request request;
                    const auto result = servicefs::fetch(*family.trees[i], request, clock::now());
                    if (result == -TU_EAGAIN)
                        continue;
                    if (result)
                        return result;
                    const tunix_compat_request wire{family.identity * 2 + i, request.id,
                                                    request.key, 0};
                    if (!user::copy_to(*process.space, address, &wire, sizeof(wire))) {
                        servicefs::requeue(*family.trees[i], request.id);
                        return -TU_EFAULT;
                    }
                    return 0;
                }
            }
        }
        const auto changed = [](void* value) {
            return __atomic_load_n(&generation, __ATOMIC_ACQUIRE) != *static_cast<uint64_t*>(value);
        };
        const auto waited = requests.wait(changed, &observed, deadline, true);
        if (waited != thread::WaitResult::ready)
            return waited == thread::WaitResult::interrupted ? -TU_EINTR : -TU_EAGAIN;
    }
}
}
