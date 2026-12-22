// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/mount_namespace.hpp>
#include <kernel/mount_propagation.hpp>
#include <kernel/task_resources.hpp>

namespace kernel::vfs {
struct NamespaceCharge;

struct MountNamespace {
    unsigned references = 1;
    uint64_t identity = 0;
    task_resource::Ticket memory;
    NamespaceCharge* charge = nullptr;
    thread::RwLock lock;
    MountTopology topology{this};
    ipc::PollSource changes;            ///< One fan-out per namespace. No allocated event queue.
    MountNamespace* previous = nullptr; ///< Ordered registry links under global admission.
    MountNamespace* next = nullptr;
    bool registered = false;
};

namespace mount_detail {
extern PropagationGraph graph;
extern uint64_t epoch;
extern MountNamespace* first_space;

/// Holds unpublished, byte-accounted backing for one prospective group.
class PreparedGroup {
public:
    PreparedGroup() = default;
    ~PreparedGroup();
    PreparedGroup(const PreparedGroup&) = delete;
    PreparedGroup& operator=(const PreparedGroup&) = delete;
    bool prepare();
    long publish(bool shared, uint64_t master, uint64_t& result);

private:
    PropagationGraph::State* state_ = nullptr;
};

void release_groups(PropagationGraph::State*);
void changed();
void register_space(MountNamespace&);
void unregister_space(MountNamespace&);
void drop_groups(MountNamespace&);
bool try_retain(MountNamespace&);
MountView* make_view(const Path&, const Path&, unsigned restrictions);
long attach(MountNamespace&, const Path&, const Path&, Path&, unsigned restrictions,
            const Path& boundary);
long detach(MountNamespace&, const Path&, bool busy = false, const Path& boundary = {});
}
}
