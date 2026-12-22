// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include "buffer.hpp"

namespace network::configuration {
/** Immutable control-plane vector shared by published snapshots and owner
 * queues. Replacement allocates before releasing the previous snapshot. */
template <class T> class SharedArray {
    struct Storage {
        size_t references = 1;
        Buffer<T> entries;
    };

public:
    SharedArray() = default;

    SharedArray(const SharedArray& other) : storage_(other.storage_) {
        retain();
    }

    SharedArray(SharedArray&& other) noexcept : storage_(other.storage_) {
        other.storage_ = nullptr;
    }

    ~SharedArray() {
        reset();
    }

    SharedArray& operator=(SharedArray other) noexcept {
        auto* previous = storage_;
        storage_ = other.storage_;
        other.storage_ = previous;
        return *this;
    }

    void reset() {
        auto* old = storage_;
        storage_ = nullptr;
        if (old && __atomic_sub_fetch(&old->references, size_t(1), __ATOMIC_ACQ_REL) == 0) {
            old->~Storage();
            free(old);
        }
    }

    bool replace(Buffer<T>&& entries) {
        if (!entries.count) {
            reset();
            return true;
        }
        auto* memory = malloc(sizeof(Storage));
        if (!memory)
            return false;
        auto* next = new (memory) Storage;
        next->entries = static_cast<Buffer<T>&&>(entries);
        reset();
        storage_ = next;
        return true;
    }

    bool replace(const T* entries, size_t count) {
        Buffer<T> copy;
        if (!copy.reserve(count))
            return false;
        for (size_t i = 0; i < count; ++i)
            copy.append(entries[i]); // Exact backing was reserved above.
        return replace(static_cast<Buffer<T>&&>(copy));
    }

    size_t size() const {
        return storage_ ? storage_->entries.count : 0;
    }

    const T* begin() const {
        return storage_ ? storage_->entries.begin() : nullptr;
    }

    const T* end() const {
        return storage_ ? storage_->entries.end() : nullptr;
    }

    const T& operator[](size_t i) const {
        return begin()[i];
    }

private:
    void retain() {
        if (storage_)
            __atomic_add_fetch(&storage_->references, size_t(1), __ATOMIC_RELAXED);
    }

    Storage* storage_ = nullptr;
};
}
