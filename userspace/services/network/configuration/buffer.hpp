// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <new>

namespace network::configuration {
/** Owning, fallible storage for control-plane records. */
template <class T> struct Buffer {
    T* entries = nullptr;
    size_t count = 0;
    size_t capacity = 0;

    Buffer() = default;
    Buffer(const Buffer&) = delete;
    Buffer& operator=(const Buffer&) = delete;

    Buffer(Buffer&& other) noexcept {
        *this = static_cast<Buffer&&>(other);
    }

    Buffer& operator=(Buffer&& other) noexcept {
        if (this != &other) {
            clear();
            entries = other.entries;
            count = other.count;
            capacity = other.capacity;
            other.entries = nullptr;
            other.count = other.capacity = 0;
        }
        return *this;
    }

    ~Buffer() {
        clear();
    }

    void clear() {
        if constexpr (!__is_trivially_copyable(T))
            for (size_t i = 0; i < count; ++i)
                entries[i].~T();
        free(entries);
        entries = nullptr;
        count = capacity = 0;
    }

    T& operator[](size_t i) {
        return entries[i];
    }

    const T& operator[](size_t i) const {
        return entries[i];
    }

    T* begin() {
        return entries;
    }

    T* end() {
        return count ? entries + count : entries;
    }

    const T* begin() const {
        return entries;
    }

    const T* end() const {
        return count ? entries + count : entries;
    }

    bool reserve(size_t required) {
        if (required <= capacity)
            return true;
        constexpr auto maximum = SIZE_MAX / sizeof(T);
        if (required > maximum)
            return false;
        const auto growth = capacity <= maximum / 2 ? capacity * 2 : maximum;
        const auto next = growth > required ? growth : required;
        T* storage;
        if constexpr (__is_trivially_copyable(T)) {
            storage = static_cast<T*>(realloc(entries, next * sizeof(T)));
            if (!storage)
                return false;
        } else {
            storage = static_cast<T*>(malloc(next * sizeof(T)));
            if (!storage)
                return false;
            for (size_t i = 0; i < count; ++i) {
                new (&storage[i]) T(static_cast<T&&>(entries[i]));
                entries[i].~T();
            }
            free(entries);
        }
        entries = storage;
        capacity = next;
        return true;
    }

    bool append(T value) {
        if (count == SIZE_MAX || !reserve(count + 1))
            return false;
        new (&entries[count++]) T(static_cast<T&&>(value));
        return true;
    }
};
}
