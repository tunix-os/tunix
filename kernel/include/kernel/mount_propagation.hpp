// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/object_index.hpp>

namespace kernel::vfs {
// Externally serialized propagation graph. Callers prepare group records before
// publication. The index owns active records and queues retired records for
// reclamation after the topology transaction unlocks.
class PropagationGraph {
public:
    struct State {
        uint64_t id = 0, master = 0;
        size_t references = 0, members = 0;
        bool shared = false;
        State* retired_next = nullptr;

    private:
        friend class PropagationGraph;
        ObjectNode lookup_;
        State* upstream_ = nullptr; // Owns one reference for the immutable master edge.
    };

    bool can_create(size_t count) const;
    long create(State& prepared, bool shared, uint64_t master, uint64_t& result);
    long join(uint64_t);
    void leave(uint64_t);
    void release(uint64_t); // Release a construction owner, not an attachment.
    const State* get(uint64_t) const;
    bool receives(uint64_t destination, uint64_t origin) const;
    long make_shared(uint64_t);
    State* take_retired();

    size_t size() const {
        return groups_.count();
    }

private:
    ObjectIndex groups_;
    State* retired_ = nullptr;
    uint64_t next_id_ = 1;
    State* find(uint64_t id) const;
};
}
