// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

namespace service::storage {
struct Source {
    uint64_t device;
    int handle;
};

// Only the control thread inserts during bootstrap. Ready's release/acquire
// publication freezes the registry before workers borrow its storage.
class Sources {
public:
    Sources() = default;
    Sources(const Sources&) = delete;
    Sources& operator=(const Sources&) = delete;

    ~Sources() {
        for (const auto& source : *this)
            close(source.handle);
        free(entries);
    }

    const Source* begin() const {
        return entries;
    }

    const Source* end() const {
        return count ? entries + count : entries;
    }

    const Source* find(uint64_t device) const {
        const auto slot = lower_bound(device);
        return slot < count && entries[slot].device == device ? &entries[slot] : nullptr;
    }

    /// Takes ownership of the handle only on success.
    int add(Source source) {
        const auto slot = lower_bound(source.device);
        if (slot < count && entries[slot].device == source.device)
            return EEXIST;
        if (!reserve())
            return ENOMEM;
        memmove(entries + slot + 1, entries + slot, (count - slot) * sizeof(Source));
        entries[slot] = source;
        ++count;
        return 0;
    }

private:
    Source* entries = nullptr;
    size_t count = 0, capacity = 0;

    size_t lower_bound(uint64_t device) const {
        size_t first = 0, last = count;
        while (first < last) {
            const auto mid = first + (last - first) / 2;
            if (entries[mid].device < device)
                first = mid + 1;
            else
                last = mid;
        }
        return first;
    }

    bool reserve() {
        if (count < capacity)
            return true;
        constexpr size_t maximum = SIZE_MAX / sizeof(Source);
        if (capacity == maximum)
            return false;
        const auto next = !capacity ? 8 : capacity > maximum / 2 ? maximum : capacity * 2;
        auto* storage = static_cast<Source*>(realloc(entries, next * sizeof(Source)));
        if (!storage)
            return false;
        entries = storage;
        capacity = next;
        return true;
    }
};

}
