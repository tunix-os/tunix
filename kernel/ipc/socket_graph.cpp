// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2027 Tunix contributors

#include "socket_graph.hpp"
#include "funded.hpp"
#include <kernel/debug.hpp>
#include <kernel/thread.hpp>

namespace kernel::ipc {
namespace {
using socket_graph::Vertex;

// Only SCM_RIGHTS carrying another descriptor-capable pair takes this
// mutex. Plain data, credential records and leaf transfers never take it.
// Queue links may change concurrently. Only graph links and the batch's
// immutable descriptor snapshot are consulted here.
constinit thread::Mutex graph;
constinit ObjectIndex drains;

struct Guard {
    Guard() {
        if (!graph.lock())
            debug::panic("socket-graph", "expected sleepable thread context");
    }

    ~Guard() {
        graph.unlock();
    }
};

// Every new edge has the same source, so a single walk from all the
// destinations suffices. Scratch links make both stack and heap use constant
// even for a deep chain. Pins in each batch keep the visited vertices live.
struct Walk {
    Vertex sentinel;
    Vertex* visited = &sentinel;
    Vertex* pending = nullptr;

    ~Walk() {
        while (visited != &sentinel) {
            auto* node = visited;
            visited = node->visited;
            node->visited = node->pending = nullptr;
        }
    }

    void enqueue(SocketRights& batch) {
        for (unsigned i = 0; i < batch.count; ++i) {
            auto* next = socket_graph::target(*batch.descriptors()[i].file);
            if (!next || next->visited)
                continue;
            next->visited = visited;
            visited = next;
            next->pending = pending;
            pending = next;
        }
    }

    bool reaches(Vertex& receiver, SocketRights& batch) {
        enqueue(batch);
        while (pending) {
            auto* current = pending;
            if (current == &receiver)
                return true;
            pending = current->pending;
            for (auto* edge = current->outgoing; edge; edge = edge->graph_next)
                enqueue(*edge);
        }
        return false;
    }
};

// Final put of a pair may synchronously discard other descriptor batches.
// Drain them on the closing thread with a worklist instead of recursing
// through arbitrarily many endpoint destructors. No allocation on close.
struct Drain {
    ObjectNode node;
    SocketRights* pending = nullptr;
};

void drop(SocketRights& batch) {
    const auto allocation = batch.allocation();
    for (unsigned i = 0; i < batch.count; ++i)
        vfs::drop_transfer(batch.descriptors()[i]);
    funded::deallocate(&batch);
    local_socket_accounting.uncharge(allocation);
}

void detach(SocketRights& batch) {
    *batch.graph_link = batch.graph_next;
    if (batch.graph_next)
        batch.graph_next->graph_link = batch.graph_link;
    batch.graph_link = nullptr;
    batch.graph_next = nullptr;
}
}

long socket_graph::reserve(Vertex& receiver, SocketRights& batch) {
    Guard guard;
    Walk walk;
    if (walk.reaches(receiver, batch))
        return -TU_ENOTSUP;
    batch.graph_next = receiver.outgoing;
    batch.graph_link = &receiver.outgoing;
    if (receiver.outgoing)
        receiver.outgoing->graph_link = &batch.graph_next;
    receiver.outgoing = &batch;
    return 0;
}

void release_socket_rights(SocketRights* rights) {
    // graph_link is maintained under the mutex. The owner alone sets nested
    // during preparation and consumes it here, after removing the queue link.
    while (rights && !rights->nested) {
        auto* next = rights->next;
        drop(*rights);
        rights = next;
    }
    if (!rights)
        return;

    Drain drain;
    {
        Guard guard;
        SocketRights* tail = nullptr;
        for (auto* batch = rights; batch; batch = batch->next) {
            if (batch->graph_link)
                detach(*batch);
            tail = batch;
        }
        const auto thread = uintptr_t(thread::current());
        if (auto* active = drains.find(thread)) {
            auto& outer = *static_cast<Drain*>(active->object);
            tail->next = outer.pending;
            outer.pending = rights;
            return;
        }
        drains.insert(drain.node, thread, &drain);
    }
    drain.pending = rights;
    while (auto* current = drain.pending) {
        drain.pending = current->next;
        drop(*current);
    }
    Guard guard;
    drains.remove(drain.node);
}
}
