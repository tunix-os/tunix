// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>

namespace tunix::loader {
/** Geometric scratch storage for trivial loader records. Callers supply the
 * owning gate where shared and retain element addresses only until growth. */
template <class T> struct Storage {
    static_assert(__is_trivially_copyable(T));
    T* data = nullptr;
    size_t count = 0, capacity = 0;

    bool push(const T& item) {
        if (count == capacity) {
            if (count > SIZE_MAX / sizeof(T) - 1)
                return false;
            const auto maximum = SIZE_MAX / sizeof(T);
            const auto next = capacity ? (capacity <= maximum / 2 ? capacity * 2 : maximum) : 8;
            auto* rows = static_cast<T*>(realloc(data, next * sizeof(T)));
            if (!rows)
                return false;
            data = rows;
            capacity = next;
        }
        data[count++] = item;
        return true;
    }

    void clear() {
        free(data);
        data = nullptr;
        count = capacity = 0;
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
        return count ? data + count : data;
    }

    const T* begin() const {
        return data;
    }

    const T* end() const {
        return count ? data + count : data;
    }
};

template <class T> struct Vector : Storage<T> {
    Vector() = default;
    Vector(const Vector&) = delete;
    Vector& operator=(const Vector&) = delete;

    ~Vector() {
        this->clear();
    }
};
}
