// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stdint.h>
#include <tunix/abi.h>
#include <tunix/credential_limits.h>

namespace kernel::security {
constexpr unsigned max_groups = TU_NGROUPS_MAX;
constexpr unsigned inline_groups = 16;

struct Ids {
    uint32_t real = 0, effective = 0, saved = 0;

    bool contains(uint32_t id) const {
        return id == real || id == effective || id == saved;
    }
};

/** Immutable supplementary group backing shared by credential snapshots. */
struct GroupBlock {
    uint64_t references = 1;
    const uint32_t* ids = nullptr;
    void (*retire)(GroupBlock&) = nullptr;
};

// Scalar IDs and short group lists remain value snapshots. Large lists share
// immutable backing; its final retirement is safe under publication locks.
struct Credentials {
    Ids user, group;
    unsigned group_count = 0;
    uint32_t groups[inline_groups]{};
    GroupBlock* extended_ = nullptr; ///< Owning reference. Use the credential lifetime operations.

    Credentials() = default;

    Credentials(const Credentials& source)
        : user(source.user), group(source.group), group_count(source.group_count),
          extended_(source.extended_) {
        if (extended_)
            __atomic_add_fetch(&extended_->references, uint64_t(1), __ATOMIC_RELAXED);
        else
            for (unsigned i = 0; i < group_count; ++i)
                groups[i] = source.groups[i];
    }

    Credentials& operator=(const Credentials& source) {
        if (&source != this) {
            Credentials replacement(source);
            user = replacement.user;
            group = replacement.group;
            swap_groups(replacement);
        }
        return *this;
    }

    ~Credentials() {
        clear_groups();
    }

    void clear_groups() {
        auto* retired = extended_;
        extended_ = nullptr;
        group_count = 0;
        if (retired && !__atomic_sub_fetch(&retired->references, uint64_t(1), __ATOMIC_ACQ_REL))
            retired->retire(*retired);
    }

    /** Transfer one owning reference to a validated, sorted large group list. */
    void adopt_groups(GroupBlock& block, unsigned count) {
        clear_groups();
        extended_ = &block;
        group_count = count;
    }

    void swap_groups(Credentials& other) {
        auto* block = extended_;
        extended_ = other.extended_;
        other.extended_ = block;
        const auto count = group_count;
        group_count = other.group_count;
        other.group_count = count;
        for (unsigned i = 0; i < inline_groups; ++i) {
            const auto id = groups[i];
            groups[i] = other.groups[i];
            other.groups[i] = id;
        }
    }

    const uint32_t* group_data() const {
        return extended_ ? extended_->ids : groups;
    }

    bool member(uint32_t gid) const {
        if (group.effective == gid)
            return true;
        if (!extended_) {
            for (unsigned i = 0; i < group_count; ++i)
                if (groups[i] == gid)
                    return true;
            return false;
        }
        unsigned begin = 0, end = group_count;
        while (begin < end) {
            const auto middle = begin + (end - begin) / 2;
            if (extended_->ids[middle] < gid)
                begin = middle + 1;
            else
                end = middle;
        }
        return begin < group_count && extended_->ids[begin] == gid;
    }

    bool allows(uint32_t mode, uint32_t uid, uint32_t gid, unsigned requested) const {
        if (user.effective == 0)
            return !(requested & 1) || (mode & TU_S_IFMT) == TU_S_IFDIR || (mode & 0111);
        const unsigned shift = user.effective == uid ? 6 : member(gid) ? 3 : 0;
        return ((mode >> shift) & requested) == requested;
    }

    bool may_signal(const Credentials& target) const {
        return user.effective == 0 || user.real == target.user.real ||
               user.real == target.user.saved || user.effective == target.user.real ||
               user.effective == target.user.saved;
    }
};
}
