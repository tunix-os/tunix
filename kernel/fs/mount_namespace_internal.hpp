#pragma once
#include <kernel/mount_namespace.hpp>
#include <kernel/mount_propagation.hpp>

namespace kernel::vfs {
struct MountNamespace {
    unsigned references = 1;
    uint64_t identity = 0;
    thread::RwLock lock;
    MountTopology topology;
    bool registered = false;
};

namespace mount_detail {
extern PropagationGraph graph;
extern uint64_t epoch;
extern MountNamespace* spaces[max_mount_namespaces];
void changed();
void register_space(MountNamespace&);
void unregister_space(MountNamespace&);
void drop_groups(MountNamespace&);
bool try_retain(MountNamespace&);
MountView* make_view(const Path&, const Path&, unsigned restrictions);
long attach(MountNamespace&, const Path&, const Path&, Path&, unsigned restrictions, const Path& boundary);
long detach(MountNamespace&, const Path&, bool busy = false, const Path& boundary = {});
}
}
