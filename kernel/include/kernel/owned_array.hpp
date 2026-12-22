// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/heap.hpp>
#include <new>
#include <stdint.h>

namespace kernel {
/// Exclusive heap storage. Fixed-size users call allocate, growing owners use ensure.
template <class T> struct OwnedArray {
    T* data = nullptr;
    size_t size = 0;
    OwnedArray() = default;
    OwnedArray(const OwnedArray&) = delete;
    OwnedArray& operator=(const OwnedArray&) = delete;

    OwnedArray(OwnedArray&& other) noexcept : data(other.data), size(other.size) {
        other.data = nullptr;
        other.size = 0;
    }

    OwnedArray& operator=(OwnedArray&& other) noexcept {
        if (this != &other) {
            reset();
            data = other.data;
            size = other.size;
            other.data = nullptr;
            other.size = 0;
        }
        return *this;
    }

    ~OwnedArray() {
        reset();
    }

    void reset() {
        for (size_t i = 0; i < size; ++i)
            data[i].~T();
        memory::deallocate(data);
        data = nullptr;
        size = 0;
    }

    bool allocate(size_t count) {
        if (data || !count || count > SIZE_MAX / sizeof(T))
            return false;
        auto* backing = memory::allocate(count * sizeof(T), alignof(T));
        if (!backing)
            return false;
        data = static_cast<T*>(backing);
        for (size_t i = 0; i < count; ++i)
            new (data + i) T{};
        size = count;
        return true;
    }

    // Parser scratch may grow until publication. Callers must drop borrows
    // before growing. DMA/IRQ owners allocate once for address stability.
    bool ensure(size_t count) {
        if (count <= size)
            return true;
        OwnedArray replacement;
        const size_t doubled = size <= SIZE_MAX / 2 ? size * 2 : size;
        if (!replacement.allocate(doubled > count ? doubled : count))
            return false;
        for (size_t i = 0; i < size; ++i)
            replacement.data[i] = static_cast<T&&>(data[i]);
        *this = static_cast<OwnedArray&&>(replacement);
        return true;
    }

    T& operator[](size_t i) {
        return data[i];
    }

    const T& operator[](size_t i) const {
        return data[i];
    }

    T* begin() {
        return data;
    }

    T* end() {
        return size ? data + size : data;
    }

    const T* begin() const {
        return data;
    }

    const T* end() const {
        return size ? data + size : data;
    }
};
}
