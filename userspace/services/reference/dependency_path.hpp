#pragma once
#include <stdint.h>

namespace service_reference {
struct ServiceNode {
    int32_t pid{};
    uint64_t instance{};
};

// Trusted composition metadata, not authority or a distributed cycle detector.
// The launcher records the entire known chain, including the leaf. Each runtime
// checks its own suffix against its process and authenticated immediate peer.
struct DependencyPath {
    static constexpr unsigned limit = 8;
    unsigned count{};
    ServiceNode nodes[limit]{};

    bool valid(ServiceNode source, ServiceNode peer) const {
        if (count < 2 || count > limit || nodes[0].pid != source.pid ||
            nodes[0].instance != source.instance || nodes[1].pid != peer.pid ||
            nodes[1].instance != peer.instance)
            return false;
        for (unsigned i = 0; i < count; ++i) {
            if (nodes[i].pid <= 0 || !nodes[i].instance)
                return false;
            for (unsigned j = 0; j < i; ++j)
                if (nodes[i].pid == nodes[j].pid)
                    return false;
        }
        return true;
    }
};
}
