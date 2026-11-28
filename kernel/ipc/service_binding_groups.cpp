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
        auto* storage = memory::allocate(sizeof(Group), alignof(Group));
        if (!storage)
            return false;
        selected = new (storage) Group{};
        auto& g = *selected;
        g.process = b.process;
        g.client = b.client;
        g.server = b.server;
        g.incarnation = b.incarnation;
        g.lanes = lanes;
#if TUNIX_SELF_TESTS
        g.physical = test_no_backing_ ? 0 : memory::pages.allocate(control_pages + 2 * lanes);
#else
        g.physical = memory::pages.allocate(control_pages + 2 * lanes);
#endif
        bool okay = g.physical != 0;
        if (okay) {
            auto* bytes = reinterpret_cast<uint8_t*>(memory::direct_base + g.physical);
            for (unsigned i = 0; i < (control_pages + 2 * lanes) * 4096; ++i)
                bytes[i] = 0;
            const unsigned counts[]{control_pages, lanes, lanes};
            unsigned offset = 0;
            for (unsigned i = 0; i < 3 && okay; ++i) {
                const auto physical = g.physical + offset * 4096;
                g.client_address[i] =
                    user::reserve_service_mapping(*g.client, physical, counts[i] * 4096, &g);
                g.server_address[i] =
                    user::reserve_service_mapping(*g.server, physical, counts[i] * 4096, &g);
                okay = g.client_address[i] && g.server_address[i] &&
                       user::prepare_service_mapping_close(*g.client, g.client_address[i], &g) &&
                       user::prepare_service_mapping_close(*g.server, g.server_address[i], &g) &&
                       user::activate_service_mapping(*g.client, g.client_address[i], &g,
                                                      user::read |
                                                          (i == 1 ? unsigned(user::write) : 0u)) &&
                       user::activate_service_mapping(*g.server, g.server_address[i], &g,
                                                      user::read |
                                                          (i == 2 ? unsigned(user::write) : 0u));
                offset += counts[i];
            }
        }
        if (!okay) {
            destroy_group(g); // Nothing was exposed; prepared regions can disappear.
            return false;
        }
        if (!admitting_groups_.insert(g.admitting, identity, &g))
            debug::panic("service-binding", "duplicate admitting group");
        g.accepts = true;
    }
    auto& g = *selected;
    const unsigned control_offset = g.issued++ * control_stride;
    if (g.issued == group_members)
        stop_group_admission(g);
    ++g.members;
    b.group = &g;
    b.lane = lane;
    b.physical = g.physical + control_offset;
    b.completion = reinterpret_cast<uint32_t*>(memory::direct_base + g.physical +
                                               (control_pages + lanes + lane) * 4096);
    b.client_address[0] = g.client_address[0] + control_offset;
    b.server_address[0] = g.server_address[0] + control_offset;
    for (unsigned i = 1; i < 3; ++i) {
        b.client_address[i] = g.client_address[i] + lane * 4096;
        b.server_address[i] = g.server_address[i] + lane * 4096;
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

void Pool::destroy_group(Group& g) {
    stop_group_admission(g);
    for (unsigned i = 0; i < 3; ++i) {
        if (g.server_address[i]) {
            const bool okay =
                g.uncertain ? user::close_service_mapping(*g.server, g.server_address[i], &g)
                            : user::revoke_service_mapping(*g.server, g.server_address[i], &g);
            if (!okay)
                debug::panic("service-binding", "lost group server mapping");
        }
        if (g.client_address[i]) {
            const bool okay =
                g.exposed ? user::close_service_mapping(*g.client, g.client_address[i], &g)
                          : user::revoke_service_mapping(*g.client, g.client_address[i], &g);
            if (!okay)
                debug::panic("service-binding", "lost group client mapping");
        }
    }
    if (g.physical)
        memory::pages.release(g.physical, control_pages + 2 * g.lanes);
    g.~Group();
    memory::deallocate(&g);
}
}
