// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "userspace/services/network/management/dhcp_configuration.hpp"
#include <assert.h>
#include <stdio.h>
using namespace network;

int main() {
    management::Configuration admitted;
    tunix_net_record lo{};
    lo.kind = TU_NET_LINK;
    lo.interface_id = lo.attachment = 1;
    lo.flags = TUNIX_NET_UP | TUNIX_NET_LOOPBACK;
    lo.mtu = 65535;
    memcpy(lo.name, "lo", 3);
    tunix_net_record local{};
    local.kind = TU_NET_ADDRESS;
    local.interface_id = local.attachment = 1;
    local.address = 0x7f000001;
    local.prefix = 8;
    tunix_net_record link{};
    link.kind = TU_NET_LINK;
    link.interface_id = 2;
    link.attachment = 17;
    link.mtu = 1500;
    link.flags = TUNIX_NET_UP;
    link.mac[0] = 2;
    memcpy(link.name, "en020000000000", 15);
    tunix_net_message input{};
    assert(admitted.records.append(lo) && admitted.records.append(local) &&
           admitted.records.append(link));
    for (const auto& record : admitted.records)
        input.records[input.count++] = record;
    auto& address = input.records[input.count++];
    address.kind = TU_NET_ADDRESS;
    address.interface_id = 2;
    address.attachment = 17;
    address.address = 0x0a000001;
    address.prefix = 24;
    auto& route = input.records[input.count++];
    route.kind = TU_NET_ROUTE;
    route.interface_id = 2;
    route.attachment = 17;
    route.address = 0x0a000000;
    route.prefix = 24;
    management::Configuration result;
    assert(!management::Configuration::prepare(input, admitted, 1, result));
    internet::SelectedRoute selected;
    assert(result.routes.select(1, 0x0a000002, 0, selected));
    assert(selected.source == 0x0a000001);
    input.records[2].flags = 0;
    assert(!management::Configuration::prepare(input, admitted, 1, result));
    assert(!result.routes.select(1, 0x0a000002, 0, selected));
    assert(!result.primary(0).address && result.records.count == input.count);
    input.records[2].flags = TUNIX_NET_UP;
    auto reject = [&](int expected) {
        const auto before = result.records.count;
        assert(management::Configuration::prepare(input, admitted, 1, result) == expected);
        assert(result.records.count == before);
    };
    address.attachment = 18;
    reject(EAGAIN);
    address.attachment = 17;
    input.records[2].mtu = 9000;
    reject(EINVAL);
    input.records[2].mtu = 1500;
    address.reserved[0] = 1;
    reject(EINVAL);
    address.reserved[0] = 0;
    address.prefix = 33;
    reject(EINVAL);
    address.prefix = 24;
    route.gateway = 0x0b000001;
    reject(EINVAL);
    route.gateway = 0;
    input.records[input.count++] = address;
    reject(EINVAL);
    --input.count;
    input.records[input.count++] = link;
    reject(EEXIST);
    --input.count;
    input.records[2].name[0] = 'x';
    reject(EINVAL);
    input.records[2].name[0] = 'e';
    input.records[0].flags = 0;
    reject(EINVAL);
    input.records[0].flags = TUNIX_NET_LOOPBACK;
    assert(!management::Configuration::prepare(input, admitted, 1, result) && !result.loopback);
    input.records[2].flags = TUNIX_NET_UP | TUNIX_NET_DHCP;
    management::Configuration base;
    assert(!management::Configuration::prepare(input, admitted, 1, base));
    autoconf::dhcp4::Lease leases[2]{};
    leases[0].address = 0x0a000003;
    leases[0].prefix = 24;
    leases[0].mtu = 1400;
    configuration::Buffer<autoconf::dhcp4::Route> lease_routes;
    assert(lease_routes.append({0, 0x0a000002, 0}));
    assert(leases[0].routes.replace(static_cast<decltype(lease_routes)&&>(lease_routes)));
    assert(!management::with_leases(base, leases, 1, result));
    assert(result.records.count == base.records.count + 2 &&
           result.primary(0).address == address.address);
    assert(result.routes.select(1, 0xc0000201, leases[0].address, selected) &&
           selected.source == leases[0].address && selected.next_hop == 0x0a000002 &&
           selected.mtu == 1400);
    assert(result.records[base.records.count].flags == TUNIX_NET_LEARNED);
    assert(lease_routes.append({0, 0x0a000002, 0}));
    for (unsigned i = 0; i < 24; ++i)
        assert(lease_routes.append({0xcb007100 + i, 0x0a000002, 32}));
    assert(leases[0].routes.replace(static_cast<decltype(lease_routes)&&>(lease_routes)));
    assert(!management::with_leases(base, leases, 1, result));
    assert(result.records.count == base.records.count + 26 &&
           result.routes.select(1, 0xcb007117, leases[0].address, selected) &&
           selected.next_hop == 0x0a000002);
    assert(lease_routes.append({0, 0x0b000001, 0}));
    assert(leases[0].routes.replace(static_cast<decltype(lease_routes)&&>(lease_routes)));
    assert(management::with_leases(base, leases, 1, result) == EINVAL);
    assert(result.records.count == base.records.count + 26);
    leases[0] = {};
    assert(!management::with_leases(base, leases, 1, result) &&
           result.records.count == base.records.count);
    assert(result.routes.select(1, 0x0a000002, 0, selected) && selected.source == address.address);
    assert(!result.routes.select(1, 0xc0000201, 0, selected));
    // The third NIC has an independent DHCP attachment and source selection.
    management::Configuration three;
    for (const auto& record : base.records)
        assert(three.records.append(record));
    for (unsigned i = 1; i < 3; ++i) {
        auto next = base.records[2];
        next.interface_id = 2 + i;
        next.attachment = 17 + i;
        next.mac[5] = i;
        next.name[13] = char('0' + i);
        assert(three.records.append(next));
    }
    autoconf::dhcp4::Lease multiple[3]{};
    multiple[2].address = 0x0a020001;
    multiple[2].prefix = 24;
    multiple[2].mtu = 1280;
    assert(!management::with_leases(three, multiple, 3, result));
    assert(!result.primary(1).address && result.primary(2).address == multiple[2].address);
    assert(result.routes.select(1, 0x0a020002, 0, selected) && selected.attachment.interface == 4 &&
           selected.attachment.generation == 19 && selected.source == multiple[2].address &&
           selected.mtu == 1280);
    assert(management::with_leases(three, multiple, UINT32_MAX, result) == EINVAL);
    // A single IPv4 link can use more than eight aliases and 32 routes.
    tunix_net_message aliases{};
    aliases.records[aliases.count++] = lo;
    aliases.records[aliases.count++] = local;
    aliases.records[aliases.count++] = link;
    for (unsigned i = 1; i <= 20; ++i) {
        auto& record = aliases.records[aliases.count++];
        record = address;
        record.address = 0x0a030000 + i;
    }
    for (unsigned i = 32; i <= 65; ++i) {
        auto& record = aliases.records[aliases.count++];
        record = route;
        record.address = 0x0a030000 + i;
        record.prefix = 32;
    }
    assert(!management::Configuration::prepare(aliases, admitted, 1, result));
    assert(result.routes.address_count() == 20);
    assert(result.routes.select(1, 0x0a030041, 0x0a030014, selected) &&
           selected.source == 0x0a030014 && selected.attachment.interface == 2);

    // A large admitted inventory and DHCP contributions can span many pages.
    management::Configuration maximum;
    assert(maximum.records.append(lo) && maximum.records.append(local));
    constexpr unsigned devices = 96;
    autoconf::dhcp4::Lease many[devices]{};
    for (unsigned i = 0; i < devices; ++i) {
        auto next = link;
        next.interface_id = next.attachment = i + 2;
        next.mac[5] = uint8_t(i);
        snprintf(next.name, sizeof(next.name), "en0200000000%02x", i);
        next.flags = TUNIX_NET_UP | TUNIX_NET_DHCP;
        assert(maximum.records.append(next));
        many[i].address = 0x0a000001 + (i << 8);
        many[i].prefix = 24;
    }
    assert(!management::with_leases(maximum, many, devices, result));
    assert(result.records.count == 3 * devices + 2 && result.routes.address_count() == devices);
    assert(result.primary(devices - 1).address == many[devices - 1].address);
    assert(result.routes.select(1, many[devices - 1].address + 1, 0, selected) &&
           selected.attachment.interface == devices + 1);
    assert(management::with_leases(maximum, many, devices + 1, result) == EINVAL);
    assert(result.records.count == 3 * devices + 2);
    puts(
        "network configuration: whole-snapshot validation, stale identity, immutable inventory and down policy passed");
}
