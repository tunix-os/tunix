// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "funded.hpp"
#include <kernel/service_bindings.hpp>
#include <kernel/debug.hpp>
#include <new>

namespace kernel::service_binding {
/** All group operations hold the backend authority gate. Membership controls
 * are append-only: a closed record is never reused while its group is mapped.
 * The same-process peers share lanes, not file rights or attachment identities.
 */
bool Pool::prepare_group(Binding& b, unsigned lanes, unsigned lane) {
    const auto identity = key(uintptr_t(b.process), b.incarnation);
    auto* node = admitting_groups_.find(identity);
    auto* selected = node ? static_cast<Group*>(node->object) : nullptr;
    if (selected && selected->lanes != lanes)
        return false;
    if (!selected) {
        auto* storage = ipc::funded::allocate(sizeof(Group), alignof(Group), control_pages * 4096);
        if (!storage)
            return false;
        selected = new (storage) Group{};
        auto& g = *selected;
        g.client = b.client;
        g.server = b.server;
        g.lanes = lanes;
#if TUNIX_SELF_TESTS
        g.physical = test_no_backing_ ? 0 : memory::pages.allocate(control_pages);
#else
        g.physical = memory::pages.allocate(control_pages);
#endif
        const bool okay = g.physical && map_group_region(g, g.physical, control_pages, 0,
                                                         g.client_control, g.server_control);
        if (!okay) {
            destroy_group(g); // Nothing was exposed; prepared regions can disappear.
            return false;
        }
        if (!admitting_groups_.insert(g.admitting, identity, &g))
            debug::panic("service-binding", "duplicate admitting group");
        g.accepts = true;
    }
    auto& g = *selected;
    auto* lane_maps = prepare_group_lane(g, lane);
    if (!lane_maps) {
        if (!g.members)
            destroy_group(g);
        return false;
    }
    const unsigned control_offset = g.issued++ * control_stride;
    if (g.issued == group_members)
        stop_group_admission(g);
    ++g.members;
    b.group = &g;
    b.lane = lane;
    b.physical = g.physical + control_offset;
    b.completion = reinterpret_cast<uint32_t*>(memory::direct_base + lane_maps->physical + 4096);
    b.client_address[0] = g.client_control + control_offset;
    b.server_address[0] = g.server_control + control_offset;
    for (unsigned i = 0; i < 2; ++i) {
        b.client_address[i + 1] = lane_maps->client_address[i];
        b.server_address[i + 1] = lane_maps->server_address[i];
    }
    return true;
}

void Pool::drop_group(Binding& b, bool detached) {
    auto& g = *b.group;
    if (!detached) {
        g.uncertain = true;
        stop_group_admission(g);
    }
    if (!--g.members)
        destroy_group(g);
}

void Pool::stop_group_admission(Group& g) {
    if (g.accepts) {
        if (!admitting_groups_.remove(g.admitting))
            debug::panic("service-binding", "lost admitting group");
        g.accepts = false;
    }
}

bool Pool::map_group_region(Group& g, uint64_t physical, unsigned pages, unsigned writer,
                            uintptr_t& client, uintptr_t& server) {
    const auto bytes = size_t(pages) * 4096;
    __builtin_memset(reinterpret_cast<void*>(memory::direct_base + physical), 0, bytes);
    client = user::reserve_service_mapping(*g.client, physical, bytes, &g);
    server = user::reserve_service_mapping(*g.server, physical, bytes, &g);
    return client && server && user::prepare_service_mapping_close(*g.client, client, &g) &&
           user::prepare_service_mapping_close(*g.server, server, &g) &&
           user::activate_service_mapping(
               *g.client, client, &g, user::read | (writer == 1 ? unsigned(user::write) : 0u)) &&
           user::activate_service_mapping(*g.server, server, &g,
                                          user::read | (writer == 2 ? unsigned(user::write) : 0u));
}

void Pool::retire_group_region(Group& g, uintptr_t client, uintptr_t server, bool exposed) {
    if (server) {
        const bool okay = exposed && g.uncertain
                              ? user::close_service_mapping(*g.server, server, &g)
                              : user::revoke_service_mapping(*g.server, server, &g);
        if (!okay)
            debug::panic("service-binding", "lost group server mapping");
    }
    if (client) {
        const bool okay = exposed && g.exposed
                              ? user::close_service_mapping(*g.client, client, &g)
                              : user::revoke_service_mapping(*g.client, client, &g);
        if (!okay)
            debug::panic("service-binding", "lost group client mapping");
    }
}

Pool::GroupLane* Pool::prepare_group_lane(Group& g, unsigned number) {
    if (auto* node = g.used_lanes.find(number))
        return static_cast<GroupLane*>(node->object);
    auto* storage = ipc::funded::allocate(sizeof(GroupLane), alignof(GroupLane), 2 * 4096);
    if (!storage)
        return nullptr;
    auto* lane = new (storage) GroupLane{};
    lane->physical = memory::pages.allocate(2);
    if (lane->physical &&
        map_group_region(g, lane->physical, 1, 1, lane->client_address[0],
                         lane->server_address[0]) &&
        map_group_region(g, lane->physical + 4096, 1, 2, lane->client_address[1],
                         lane->server_address[1])) {
        g.used_lanes.insert(lane->index, number, lane);
        return lane;
    }
    // A sibling lane can be serving live calls. This candidate was never
    // published, so roll back only its freshly prepared addresses.
    for (unsigned i = 0; i < 2; ++i)
        retire_group_region(g, lane->client_address[i], lane->server_address[i], false);
    if (lane->physical)
        memory::pages.release(lane->physical, 2);
    lane->~GroupLane();
    ipc::funded::deallocate(lane);
    return nullptr;
}

void Pool::destroy_group(Group& g) {
    stop_group_admission(g);
    while (auto* node = g.used_lanes.lower_bound(0)) {
        auto* lane = static_cast<GroupLane*>(node->object);
        g.used_lanes.remove(*node);
        for (unsigned i = 0; i < 2; ++i)
            retire_group_region(g, lane->client_address[i], lane->server_address[i], true);
        memory::pages.release(lane->physical, 2);
        lane->~GroupLane();
        ipc::funded::deallocate(lane);
    }
    retire_group_region(g, g.client_control, g.server_control, true);
    if (g.physical)
        memory::pages.release(g.physical, control_pages);
    g.~Group();
    ipc::funded::deallocate(&g);
}
}
