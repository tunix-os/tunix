#include "userspace/services/network/management/configuration.hpp"
#include <assert.h>
#include <stdio.h>
using namespace network;

int main() {
    management::Configuration admitted;
    auto& lo = admitted.records[admitted.count++];
    lo.kind = TU_NET_LINK;
    lo.interface_id = lo.attachment = 1;
    lo.flags = TUNIX_NET_UP | TUNIX_NET_LOOPBACK;
    lo.mtu = 65535;
    memcpy(lo.name, "lo", 3);
    auto& local = admitted.records[admitted.count++];
    local.kind = TU_NET_ADDRESS;
    local.interface_id = local.attachment = 1;
    local.address = 0x7f000001;
    local.prefix = 8;
    auto& link = admitted.records[admitted.count++];
    link.kind = TU_NET_LINK;
    link.interface_id = 2;
    link.attachment = 17;
    link.mtu = 1500;
    link.flags = TUNIX_NET_UP;
    link.mac[0] = 2;
    memcpy(link.name, "en020000000000", 15);
    tunix_net_message input{};
    input.count = admitted.count;
    memcpy(input.records, admitted.records, sizeof(input.records));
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
    assert(!result.primary[0].address && result.count == input.count);
    input.records[2].flags = TUNIX_NET_UP;
    auto reject = [&](int expected) {
        result.count = 63;
        assert(management::Configuration::prepare(input, admitted, 1, result) == expected);
        assert(result.count == 63);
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
    puts(
        "network configuration: whole-snapshot validation, stale identity, immutable inventory and down policy passed");
}
