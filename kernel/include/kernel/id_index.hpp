// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stddef.h>
#include <stdint.h>
#include <new>

namespace kernel {
/// Sparse positive 31-bit identities: 11 root bits, 12 directory bits, 8 slot
/// bits. Directories remain installed until quiescent teardown, so lookup needs
/// only its leaf lock. Policy supplies Lock, Guard, allocate and deallocate.
/// Callbacks run under that leaf lock: pin objects there, never allocate/block.
template <class Value, class Policy, class Generation = uint64_t> class IdIndex {
    static_assert(__is_trivially_copyable(Value), "index values must be plain lifetime records");
    static_assert(Generation(-1) > 0 && sizeof(Generation) <= sizeof(uint64_t));

public:
    struct Identity {
        uint32_t number = 0;
        uint64_t generation = 0;
    };
    enum class Error { none, memory, exhausted };

    struct Result {
        Identity identity;
        Error error;
    };

    struct Statistics {
        size_t reserved = 0, published = 0, bytes = 0;
    };

    constexpr explicit IdIndex(uint32_t maximum = INT32_MAX)
        : maximum_(maximum <= INT32_MAX ? maximum : INT32_MAX) {
        reset_available();
    }

    IdIndex(const IdIndex&) = delete;
    IdIndex& operator=(const IdIndex&) = delete;

    /// Claim an unpublished identity. Release it even if object construction fails.
    Result reserve() {
        Prepared<Directory> directory;
        Prepared<Leaf> leaf;
        for (;;) {
            bool need_directory = false;
            {
                typename Policy::Guard guard(lock_);
                if (!summary_)
                    return {{}, Error::exhausted};
                const unsigned word = __builtin_ctz(summary_);
                const unsigned root = word * 64 + __builtin_ctzll(available_[word]);
                auto* d = roots_[root];
                if (!d && directory.pointer) {
                    d = directory.take();
                    const unsigned last = root == (maximum_ >> 20) ? (maximum_ >> 8) & 4095 : 4095;
                    d->summary = 0;
                    for (unsigned i = 0; i < 64; ++i) {
                        d->available[i] = mask(last, i);
                        if (d->available[i])
                            d->summary |= 1ull << i;
                    }
                    __atomic_store_n(&roots_[root], d, __ATOMIC_RELEASE);
                    bytes_ += sizeof(Directory);
                }
                if (!d) {
                    need_directory = true;
                } else {
                    const unsigned dw = __builtin_ctzll(d->summary);
                    const unsigned branch = dw * 64 + __builtin_ctzll(d->available[dw]);
                    auto* l = d->leaves[branch];
                    if (!l && leaf.pointer) {
                        l = leaf.take();
                        const unsigned last =
                            root == (maximum_ >> 20) && branch == ((maximum_ >> 8) & 4095)
                                ? maximum_ & 255
                                : 255;
                        l->summary = 0;
                        for (unsigned i = 0; i < 4; ++i) {
                            l->available[i] = mask(last, i);
                            if (l->available[i])
                                l->summary |= 1u << i;
                        }
                        if (!root && !branch)
                            l->available[0] &= ~uint64_t(1); // PID zero is never allocated.
                        __atomic_store_n(&d->leaves[branch], l, __ATOMIC_RELEASE);
                        bytes_ += sizeof(Leaf);
                    }
                    if (l) {
                        typename Policy::Guard leaf_guard(l->lock);
                        const unsigned lw = __builtin_ctz(l->summary);
                        const unsigned slot = lw * 64 + __builtin_ctzll(l->available[lw]);
                        auto& entry = l->entries[slot];
                        l->available[lw] &= ~(1ull << (slot % 64));
                        if (!l->available[lw])
                            l->summary &= ~(1u << lw);
                        if (!l->summary) {
                            d->available[dw] &= ~(1ull << (branch % 64));
                            if (!d->available[dw])
                                d->summary &= ~(1ull << dw);
                            if (!d->summary) {
                                available_[word] &= ~(1ull << (root % 64));
                                if (!available_[word])
                                    summary_ &= ~(1u << word);
                            }
                        }
                        ++entry.generation;
                        entry.reserved = true;
                        ++reserved_;
                        return {{{(root << 20) | (branch << 8) | slot}, entry.generation},
                                Error::none};
                    }
                }
            }
            // No index lock spans allocation or disposal of a losing candidate.
            if (need_directory) {
                if (!directory.prepare())
                    return {{}, Error::memory};
            } else if (!leaf.prepare()) {
                return {{}, Error::memory};
            }
        }
    }

    /// Publish once. A stale generation cannot overwrite a reused slot.
    bool publish(Identity identity, const Value& value) {
        auto* leaf = find(identity.number);
        if (!leaf)
            return false;
        typename Policy::Guard guard(leaf->lock);
        auto& entry = leaf->entries[identity.number & 255];
        if (!entry.reserved || entry.published || entry.generation != identity.generation)
            return false;
        entry.value = value;
        entry.published = true;
        __atomic_add_fetch(&published_, size_t(1), __ATOMIC_RELAXED);
        return true;
    }

    /// Look up the current occupant by number, without checking its generation.
    template <class Callback> bool visit(uint32_t number, Callback callback) {
        return visit(Identity{number, 0}, callback);
    }

    /// Run callback under the leaf lock. Pin any object needed after return
    /// inside the callback. Generation zero accepts any published occupant.
    template <class Callback> bool visit(Identity identity, Callback callback) {
        auto* leaf = find(identity.number);
        if (!leaf)
            return false;
        typename Policy::Guard guard(leaf->lock);
        auto& entry = leaf->entries[identity.number & 255];
        if (!entry.published || (identity.generation && entry.generation != identity.generation))
            return false;
        callback(entry.value);
        return true;
    }

    /// Caller removes all external authority/memberships before releasing a
    /// reservation. Previously pinned objects can outlive numeric-ID reuse.
    bool release(Identity identity) {
        return release_if(identity, [](Value&) { return true; });
    }

    template <class Callback> bool release_if(Identity identity, Callback remove) {
        typename Policy::Guard guard(lock_);
        auto* leaf = find(identity.number);
        if (!leaf)
            return false;
        typename Policy::Guard leaf_guard(leaf->lock);
        auto& entry = leaf->entries[identity.number & 255];
        if (!entry.reserved || entry.generation != identity.generation)
            return false;
        if (!remove(entry.value))
            return false;
        if (entry.published)
            __atomic_sub_fetch(&published_, size_t(1), __ATOMIC_RELAXED);
        entry.published = entry.reserved = false;
        entry.value = {};
        --reserved_;
        // A terminal incarnation permanently retires its numeric slot.
        if (entry.generation != Generation(-1)) {
            const unsigned root = identity.number >> 20;
            const unsigned branch = (identity.number >> 8) & 4095;
            const unsigned slot = identity.number & 255;
            leaf->available[slot / 64] |= 1ull << (slot % 64);
            leaf->summary |= 1u << (slot / 64);
            auto* directory = roots_[root];
            directory->available[branch / 64] |= 1ull << (branch % 64);
            directory->summary |= 1ull << (branch / 64);
            available_[root / 64] |= 1ull << (root % 64);
            summary_ |= 1u << (root / 64);
        }
        return true;
    }

    Statistics statistics() {
        typename Policy::Guard guard(lock_);
        return {reserved_, __atomic_load_n(&published_, __ATOMIC_RELAXED), bytes_};
    }

    /// Explicit quiescent teardown only: no concurrent lookup or reservation.
    /// Runtime registries retain empty pages until a separate trim protocol exists.
    bool clear() {
        if (reserved_)
            return false;
        for (auto*& directory : roots_) {
            if (!directory)
                continue;
            for (auto* leaf : directory->leaves) {
                if (!leaf)
                    continue;
                leaf->~Leaf();
                Policy::deallocate(leaf);
            }
            directory->~Directory();
            Policy::deallocate(directory);
            directory = nullptr;
        }
        reset_available();
        bytes_ = 0;
        return true;
    }

private:
    struct Entry {
        Value value{};
        Generation generation = 0;
        bool reserved = false, published = false;
    };

    struct Leaf {
        typename Policy::Lock lock;
        Entry entries[256]{};
        uint64_t available[4]{UINT64_MAX, UINT64_MAX, UINT64_MAX, UINT64_MAX};
        unsigned summary = 15;
    };

    struct Directory {
        Leaf* leaves[4096]{};
        uint64_t available[64]{};
        uint64_t summary = UINT64_MAX;

        Directory() {
            for (auto& word : available)
                word = UINT64_MAX;
        }
    };

    template <class T> struct Prepared {
        T* pointer = nullptr;

        ~Prepared() {
            if (pointer) {
                pointer->~T();
                Policy::deallocate(pointer);
            }
        }

        bool prepare() {
            if (pointer)
                return true;
            auto* storage = Policy::allocate(sizeof(T), alignof(T));
            if (!storage)
                return false;
            pointer = new (storage) T;
            return true;
        }

        T* take() {
            auto* result = pointer;
            pointer = nullptr;
            return result;
        }
    };

    Leaf* find(uint32_t number) {
        if (!number || number > INT32_MAX)
            return nullptr;
        auto* directory = __atomic_load_n(&roots_[number >> 20], __ATOMIC_ACQUIRE);
        return directory
                   ? __atomic_load_n(&directory->leaves[(number >> 8) & 4095], __ATOMIC_ACQUIRE)
                   : nullptr;
    }

    static constexpr uint64_t mask(unsigned last, unsigned word) {
        if (word * 64 > last)
            return 0;
        const auto count = last - word * 64 + 1;
        return count >= 64 ? UINT64_MAX : (1ull << count) - 1;
    }

    constexpr void reset_available() {
        summary_ = 0;
        for (unsigned i = 0; i < 32; ++i) {
            available_[i] = maximum_ ? mask(maximum_ >> 20, i) : 0;
            if (available_[i])
                summary_ |= 1u << i;
        }
    }

    typename Policy::Lock lock_;
    Directory* roots_[2048]{};
    uint64_t available_[32]{};
    uint32_t summary_ = 0;
    const uint32_t maximum_;
    size_t reserved_ = 0, published_ = 0, bytes_ = 0;
};
}
