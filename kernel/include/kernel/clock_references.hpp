#pragma once
#include <tunix/cpu_clock.h>
#include <stdint.h>

namespace kernel::account {
// Caller serializes this value with a sleepable process-local mutex. Entries
// are weak identities: no task/process reference, allocation or destructor.
// Fork copies the table and next token; exec preserves both. Never wrap tokens.
struct ClockReferences {
    static constexpr unsigned capacity = 256;

    struct Entry {
        tunix_clock_target target{};
        int32_t id = 0;
        uint64_t observed_ns = 0;
    };

    Entry entries[capacity]{};
    uint32_t next = 16; // 0..3 are built-in clocks; leave room for other constants.

    static bool same(const tunix_clock_target& a, const tunix_clock_target& b) {
        return a.pid == b.pid && a.tid == b.tid && a.process_generation == b.process_generation &&
               a.thread_incarnation == b.thread_incarnation;
    }

    Entry* get(int32_t id) {
        for (auto& e : entries)
            if (e.id && e.id == id)
                return &e;
        return nullptr;
    }

    bool observe(int32_t id, uint64_t& value) {
        auto* entry = get(id);
        if (!entry)
            return false;
        // Qualified clocks still have bounded cross-CPU skew. An observation
        // must not go backwards when it follows a sample on another CPU.
        if (value < entry->observed_ns)
            value = entry->observed_ns;
        else
            entry->observed_ns = value;
        return true;
    }

    int32_t find(const tunix_clock_target& target) const {
        for (const auto& e : entries)
            if (e.id && same(e.target, target))
                return e.id;
        return 0;
    }

    int32_t insert(const tunix_clock_target& target) {
        if (auto id = find(target))
            return id;
        if (next > INT32_MAX)
            return 0;
        for (auto& e : entries) {
            if (!e.id) {
                e = {target, int32_t(next++), 0};
                return e.id;
            }
        }
        return 0;
    }
};
}
