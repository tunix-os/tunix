// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/cap_profile.hpp>
#include <kernel/heap.hpp>
#include "../proc/user_internal.hpp"
#include <new>
#include <tunix/exec_limits.h>

namespace kernel::cap_profile {
namespace {
SpinLock publications;
Generation* buckets[128]{};

bool same_bytes(const void* left, const void* right, size_t bytes) {
    const auto* a = static_cast<const uint8_t*>(left);
    const auto* b = static_cast<const uint8_t*>(right);
    for (size_t i = 0; i < bytes; ++i)
        if (a[i] != b[i])
            return false;
    return true;
}

int compare_digest(const uint8_t* left, const uint8_t* right) {
    for (unsigned i = 0; i < 32; ++i)
        if (left[i] != right[i])
            return int(left[i]) - int(right[i]);
    return 0;
}

bool same_name(const char* a, const char* b) {
    while (*a && *a == *b) {
        ++a;
        ++b;
    }
    return *a == *b;
}

template <size_t N> bool terminated(const char (&name)[N]) {
    for (char c : name)
        if (!c)
            return true;
    return false;
}

Generation** find(const char* name) {
    unsigned hash = 2166136261u;
    for (const char* p = name; *p; ++p)
        hash = (hash ^ uint8_t(*p)) * 16777619u;
    auto** slot = &buckets[hash % 128];
    while (*slot && !same_name((*slot)->spec.name, name))
        slot = &(*slot)->next;
    return slot;
}
}

bool boot_view(user::Process& process) {
    auto* boot = vfs::acquire_boot_namespace();
    const bool same = boot && process.filesystem->mounts == boot;
    vfs::release(boot);
    return same;
}

void release(Generation* g) {
    if (g && __atomic_sub_fetch(&g->references, 1u, __ATOMIC_ACQ_REL) == 0) {
        g->~Generation();
        memory::deallocate(g);
    }
}

Generation* lookup(const char* name) {
    LockedIrq guard(publications);
    auto* g = *find(name);
    if (g)
        __atomic_add_fetch(&g->references, 1u, __ATOMIC_RELAXED);
    return g;
}

long publish(user::Process& p, uintptr_t address) {
    tunix_cap_generation header;
    if (!user::copy_from(*p.space, &header, address, sizeof(header)))
        return -TU_EFAULT;
    if (header.version != 1 || header.size != sizeof(header) || !header.generation ||
        header.generation > INT64_MAX ||
        (header.service_flags &
         ~(TU_CAP_COMPAT_VIEW | TU_CAP_REMOTE_AUTH | TU_CAP_SESSION_LISTENER |
           TU_CAP_SESSION_MONITOR | TU_CAP_JIT_CODE)) ||
        header.argument_bytes > TU_ARG_MAX || !header.member_count ||
        header.member_count > (SIZE_MAX - sizeof(Generation) - header.argument_bytes) / 32 ||
        !header.name[0] || !terminated(header.name) || header.entry[0] != '/' ||
        !terminated(header.entry) || ((header.tcp_bind[0][0] | header.tcp_bind[1][0]) & 1))
        return -TU_EINVAL;
    const size_t bytes = header.member_count * 32;
    auto* storage =
        memory::allocate(sizeof(Generation) + bytes + header.argument_bytes, alignof(Generation));
    if (!storage)
        return -TU_ENOMEM;
    auto* g = new (storage) Generation;
    if (!user::copy_from(*p.space, g + 1, header.digests, bytes)) {
        release(g);
        return -TU_EFAULT;
    }
    for (size_t i = 2; i < header.member_count; ++i)
        if (compare_digest(g->hashes() + (i - 1) * 32, g->hashes() + i * 32) > 0) {
            release(g);
            return -TU_EINVAL;
        }
    g->spec = header;
    g->spec.digests = g->spec.arguments = 0;
    if (header.argument_bytes) {
        auto* args = const_cast<char*>(g->arguments());
        if (!user::copy_from(*p.space, args, header.arguments, header.argument_bytes)) {
            release(g);
            return -TU_EFAULT;
        }
        if (args[header.argument_bytes - 1]) {
            release(g);
            return -TU_EINVAL;
        }
    }
    // A repeated boot/admin reconciliation must preserve existing live grants.
    // Compare immutable payloads outside the registry lock, then revalidate
    // the snapshot before deciding that this publication was redundant.
    auto* snapshot = lookup(header.name);
    const bool equivalent =
        snapshot && snapshot->spec.generation == header.generation &&
        snapshot->spec.launcher_uid == header.launcher_uid &&
        snapshot->spec.run_uid == header.run_uid && snapshot->spec.run_gid == header.run_gid &&
        snapshot->spec.service_flags == header.service_flags &&
        snapshot->spec.argument_bytes == header.argument_bytes &&
        same_bytes(snapshot->arguments(), g->arguments(), header.argument_bytes) &&
        same_bytes(snapshot->spec.tcp_bind, header.tcp_bind, sizeof(header.tcp_bind)) &&
        snapshot->spec.member_count == header.member_count &&
        same_name(snapshot->spec.entry, header.entry) &&
        same_bytes(snapshot->hashes(), g->hashes(), bytes);
    Generation* old;
    {
        LockedIrq guard(publications);
        auto** slot = find(header.name);
        if (equivalent && *slot == snapshot) {
            old = g;
        } else {
            old = *slot;
            g->next = old ? old->next : nullptr;
            *slot = g;
            if (old)
                __atomic_store_n(&old->revoked, true, __ATOMIC_RELEASE);
        }
    }
    release(snapshot);
    release(old);
    return 0;
}

long disable(const char* name) {
    Generation* old;
    {
        LockedIrq guard(publications);
        auto** slot = find(name);
        old = *slot;
        if (old) {
            *slot = old->next;
            __atomic_store_n(&old->revoked, true, __ATOMIC_RELEASE);
        }
    }
    release(old);
    return 0;
}

long Generation::check(const vfs::Image& image, bool entry) const {
    uint8_t digest[32];
    if (auto error = image.sha256(digest))
        return error;
    if (!compare_digest(digest, hashes()))
        return 0;
    size_t low = 1, high = entry ? 1 : spec.member_count;
    while (low < high) {
        const auto middle = low + (high - low) / 2;
        const auto difference = compare_digest(digest, hashes() + middle * 32);
        if (!difference)
            return 0;
        if (difference < 0)
            high = middle;
        else
            low = middle + 1;
    }
    return -TU_EACCES;
}
}
