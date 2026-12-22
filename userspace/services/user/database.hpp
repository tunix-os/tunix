// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include "password.hpp"
#include <tunix/credential_limits.h>
#include <tunix/internal/account_ids.hpp>
#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <new>

namespace service::users {

/// Fallible, move-only storage. Wipe old allocations because account rows
/// can contain password verifiers even between reallocations and publication.
template <class T> class Records {
public:
    Records() = default;
    Records(const Records&) = delete;
    Records& operator=(const Records&) = delete;

    Records(Records&& other) noexcept {
        swap(other);
    }

    Records& operator=(Records&& other) noexcept {
        Records old(static_cast<Records&&>(*this));
        swap(other);
        return *this;
    }

    ~Records() {
        for (auto& value : *this)
            value.~T();
        if (data_)
            explicit_bzero(data_, size_ * sizeof(T));
        free(data_);
    }

    bool grow(size_t size) {
        constexpr size_t maximum = PTRDIFF_MAX / sizeof(T);
        if (size > maximum)
            return false;
        if (size > capacity_) {
            const auto doubled = capacity_ < maximum / 2 ? capacity_ * 2 : maximum;
            const auto capacity = size > doubled ? size : doubled;
            auto* storage = static_cast<T*>(malloc(capacity * sizeof(T)));
            if (!storage)
                return false;
            for (size_t i = 0; i < size_; ++i) {
                new (storage + i) T(static_cast<T&&>(data_[i]));
                data_[i].~T();
            }
            if (data_)
                explicit_bzero(data_, size_ * sizeof(T));
            free(data_);
            data_ = storage;
            capacity_ = capacity;
        }
        while (size_ < size)
            new (data_ + size_++) T{};
        return true;
    }

    void pop_back() {
        if (!size_)
            return;
        auto* last = data_ + --size_;
        last->~T();
        explicit_bzero(last, sizeof(T));
    }

    size_t size() const {
        return size_;
    }

    T* begin() {
        return data_;
    }

    T* end() {
        return size_ ? data_ + size_ : data_;
    }

    const T* begin() const {
        return data_;
    }

    const T* end() const {
        return size_ ? data_ + size_ : data_;
    }

    T& operator[](size_t slot) {
        return data_[slot];
    }

    const T& operator[](size_t slot) const {
        return data_[slot];
    }

private:
    T* data_ = nullptr;
    size_t size_ = 0, capacity_ = 0;

    void swap(Records& other) {
        auto* data = data_;
        const auto size = size_, capacity = capacity_;
        data_ = other.data_;
        size_ = other.size_;
        capacity_ = other.capacity_;
        other.data_ = data;
        other.size_ = size;
        other.capacity_ = capacity;
    }
};

/** Authoritative account record. Never send hash to a client or public file.
 * Slot numbers are store-local. Login IDs advance monotonically. Service IDs
 * stay reserved across package removal. Existing credentials survive edits.
 */
struct Account {
    bool used = false;
    char name[33]{}, description[129]{}, home[257]{}, shell[257]{};
    uint32_t uid = 0, gid = 0;
    char hash[Password::maximum_hash]{};
    // Shadow days: last change, min/max age, warning, inactivity, expiry,
    // reserved. -1 represents an unset field, not an immediately expired ID.
    int64_t aging[7]{-1, -1, -1, -1, -1, -1, -1};
};

/** Membership refers to stable account slots, not borrowed name pointers.
 * Rename changes presentation without changing membership; deletion clears
 * references before a slot can be used by a different identity. */
struct Group {
    bool used = false;
    char name[33]{};
    uint32_t gid = 0;
    Records<unsigned> members;
    bool contains(unsigned slot) const;
    bool set(unsigned slot, bool member);

private:
    size_t lower_bound(unsigned slot) const;
};

/// Only image/bootstrap policy supplies core IDs. Explicit primary group
/// membership is independent of the class of a newly allocated UID.
enum class IdClass { login, system };

/** Immutable after publication. An edit fallibly clones the published store.
 * Hash workers pin existing revisions and revalidate before authorizing.
 * Filesystem persistence is a separate boundary, keeping policy tests pure.
 * @see [Account architecture](multi-user.md)
 */
class Database {
public:
    Records<Account> accounts;
    Records<Group> groups;
    uint64_t revision = 1;
    uint32_t next_uid = tunix::accounts::login_min, next_gid = tunix::accounts::login_min;

    int user(const char*) const;
    int user(uint32_t uid) const;
    int group(const char*) const;
    int group(uint32_t gid) const;
    bool clone_from(const Database&);
    int account_slot(bool reuse = true);
    int group_slot(bool reuse = true);
    /** Strict canonical names for newly created local identities. */
    static bool name_valid(const char*);
    /** Validate uniqueness, root identity, monotonic counters, paths, hashes
     * and complete primary/supplementary group bounds before publication. */
    int validate() const;
    /** Return a slot or negative errno. System creation cannot consume login
     * IDs even when the system range is full. New password records are locked. */
    int add_user(const char* name, uint32_t gid, const char* home, const char* shell,
                 IdClass kind = IdClass::login);
    int add_group(const char* name, IdClass kind = IdClass::login);
    int remove_user(const char* name);
    int remove_group(const char* name);
    int rename_user(const char* before, const char* after);
    int rename_group(const char* before, const char* after);
    enum class GroupEdit { replace, append, remove };
    /** Resolve names and decimal IDs in a private candidate. Discard the
     * candidate on any error. The list need not be NUL-terminated. */
    int supplementary(unsigned slot, const char* list, size_t length, GroupEdit mode);
    int membership(const char* user, const char* group, bool add);
    /** Exact unique credential list, including the primary GID once. */
    int credentials(unsigned user, Records<uint32_t>& gids) const;
    bool administrator(unsigned user) const;
};
}
