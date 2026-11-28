#include "userspace/services/network/ipv6/neighbor.hpp"
#include "userspace/services/network/ipv6/owner.hpp"
#include "userspace/services/network/autoconf/router_dns.hpp"
#include <stdlib.h>
#include <new>
#include <assert.h>
#include <stdio.h>

namespace {
using namespace network::ipv6;
using namespace network;
Address source{{0x20, 1, 0xd, 0xb8, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 1}};
Address target{{0x20, 1, 0xd, 0xb8, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 2}};

void addresses() {
    assert(!source.unspecified() && source.unicast() && !source.multicast());
    assert(source.common_prefix(target) == 126);
    for (unsigned prefix = 0; prefix <= 128; ++prefix) {
        const auto network = source.network(prefix);
        assert(source.matches(network, prefix) && network.network(prefix) == network);
    }
    assert(!source.matches(target, 129));
    const auto solicited = source.solicited_node();
    assert(solicited.multicast() && solicited.multicast_scope() == 2);
    const internet::Mac expected{{0x33, 0x33, 0xff, 0, 0, 1}};
    assert(solicited.ethernet_multicast() == expected);
    const auto local = link_local({{0x52, 0x54, 0, 0x12, 0x34, 0x56}});
    assert(local.link_local() && local.bytes[8] == 0x50 && local.bytes[11] == 0xff &&
           local.bytes[12] == 0xfe && local.bytes[15] == 0x56);
}

void udp() {
    uint8_t datagram[32], packet[128];
    const uint8_t payload[]{1, 2, 3, 4, 5};
    const auto size =
        encode_udp(source, target, 546, 547, {payload, 5}, datagram, sizeof(datagram));
    assert(size == 13);
    const auto length = encode(source, target, 17, 1, {datagram, size}, packet, sizeof(packet));
    Packet decoded;
    assert(decode({packet, length}, decoded) == Decode::okay);
    Datagram value;
    assert(decode_udp(decoded, value) && value.source == 546 && value.destination == 547 &&
           value.payload.size == 5 && !memcmp(value.payload.data, payload, 5));
    packet[length] = 0xff; // Ethernet padding cannot enter the upper-layer checksum.
    assert(decode({packet, length + 1}, decoded) == Decode::okay && decode_udp(decoded, value));
    for (size_t truncated = 0; truncated < length; ++truncated) {
        Packet intact;
        intact.hop_limit = 123;
        assert(decode({packet, truncated}, intact) == Decode::truncated && intact.hop_limit == 123);
    }
    const auto checksum = read16(packet + 46);
    write16(packet + 46, 0);
    assert(decode({packet, length}, decoded) == Decode::okay && !decode_udp(decoded, value));
    write16(packet + 46, checksum);
    packet[length - 1] ^= 1;
    assert(decode({packet, length}, decoded) == Decode::okay && !decode_udp(decoded, value));
}

void extensions() {
    uint8_t packet[128];
    // Router Alert, followed by a Destination Options header and UDP bytes.
    uint8_t payload[]{60, 0, 5, 2, 0, 0, 1, 0, 17, 0, 1,    4,
                      0,  0, 0, 0, 0, 1, 0, 2, 0,  8, 0x12, 0x34};
    auto length =
        encode(source, all_nodes, 0, 1, {payload, sizeof(payload)}, packet, sizeof(packet));
    Packet value;
    assert(decode({packet, length}, value) == Decode::okay && value.has_router_alert &&
           value.router_alert == 0 && value.next == 17 && value.payload.size == 8);
    Problem problem;
    packet[50] = 0xc2; // Unknown action 11 option on multicast is discarded.
    assert(decode({packet, length}, value, &problem) == Decode::discard);
    packet[50] = 0x82;
    assert(decode({packet, length}, value, &problem) == Decode::parameter && problem.code == 2 &&
           problem.pointer == 50 && problem.notify_on_multicast);
    packet[50] = 0x22; // Unknown action 00 is skipped.
    assert(decode({packet, length}, value) == Decode::okay);
    packet[48] = 0; // Hop-by-hop is valid only directly after the base header.
    assert(decode({packet, length}, value, &problem) == Decode::parameter && problem.code == 1);

    uint8_t fragment[]{17, 0, 0, 1, 0x12, 0x34, 0x56, 0x78, 1, 2, 3, 4, 5, 6, 7, 8};
    length = encode(source, target, 44, 64, {fragment, sizeof(fragment)}, packet, sizeof(packet));
    assert(decode({packet, length}, value) == Decode::fragment && value.more_fragments &&
           value.identification == 0x12345678 && value.payload.size == 8);
    packet[43] = 0;
    assert(decode({packet, length}, value) == Decode::okay && value.fragmented &&
           !value.more_fragments && !value.fragment_offset);
    packet[43] = 3;
    assert(decode({packet, length}, value) == Decode::malformed);
    packet[43] = 1;
    write16(packet + 4, 15);
    assert(decode({packet, length - 1}, value) == Decode::malformed);
}

void extension_lengths() {
    // One valid 264-byte options header containing two large non-padding TLVs.
    uint8_t payload[272]{17, 32, 0x22, 255}, packet[312];
    payload[259] = 0x22;
    payload[260] = 3;
    auto length = encode(source, target, 60, 64, {payload, sizeof(payload)}, packet, sizeof(packet));
    Packet decoded;
    assert(decode({packet, length}, decoded) == Decode::okay && decoded.payload.size == 8);
    packet[300] = 4;
    assert(decode({packet, length}, decoded) == Decode::malformed);

    // A single header can contain eight non-padding options. Padding does
    // not count toward that total and has its own alignment validation.
    uint8_t options[24]{17, 2};
    for (unsigned i = 2; i < 18; i += 2)
        options[i] = 0x22;
    length = encode(source, target, 60, 64, {options, sizeof(options)}, packet, sizeof(packet));
    assert(decode({packet, length}, decoded) == Decode::okay);
    packet[58] = 0x22;
    assert(decode({packet, length}, decoded) == Decode::discard);
    packet[58] = 1;
    packet[59] = 4;
    packet[60] = 1;
    assert(decode({packet, length}, decoded) == Decode::discard);
}

void discovery_messages() {
    uint8_t message[128], packet[256];
    const internet::Mac mac{{0x52, 0x54, 0, 0, 0, 1}};
    auto size = encode_discovery({}, source.solicited_node(), 135, source, mac, false, message,
                                 sizeof(message));
    assert(size == 24); // DAD has no source link-layer option.
    auto length =
        encode({}, source.solicited_node(), 58, 255, {message, size}, packet, sizeof(packet));
    Packet value;
    Discovery nd;
    assert(decode({packet, length}, value) == Decode::okay && discovery(value, nd) &&
           nd.target == source && !nd.has_mac);
    value.fragmented = true;
    assert(!discovery(value, nd));
    value.fragmented = false;
    value.hop_limit = 254;
    assert(!discovery(value, nd));
    size = encode_discovery(target, source, 136, target, mac, true, message, sizeof(message));
    length = encode(target, source, 58, 255, {message, size}, packet, sizeof(packet));
    assert(decode({packet, length}, value) == Decode::okay && discovery(value, nd) && nd.has_mac &&
           nd.mac == mac && nd.solicited && nd.override_link);
    packet[length - 1] ^= 1;
    assert(decode({packet, length}, value) == Decode::okay && !discovery(value, nd));
    assert(!encode_discovery(target, all_nodes, 136, target, mac, true, message, sizeof(message)));
}

void neighbor_states() {
    Neighbors neighbors;
    unsigned multicast = 0, unicast = 0, failed = 0;
    auto probe = [&](Address address, bool directed, internet::Mac) {
        assert(address == source);
        ++(directed ? unicast : multicast);
    };
    auto failure = [&](Address address) {
        assert(address == source);
        ++failed;
    };
    auto* entry = neighbors.resolve(source, 0);
    assert(entry && !entry->usable());
    neighbors.tick(0, probe, failure);
    assert(multicast == 1);
    Discovery advertisement;
    advertisement.type = 136;
    advertisement.target = source;
    advertisement.has_mac = true;
    advertisement.mac = {{0x52, 0x54, 0, 0, 0, 1}};
    advertisement.solicited = true;
    assert(neighbors.advertise(advertisement, 1) && entry->usable());
    neighbors.tick(31 * Neighbors::second, probe, failure);
    assert(entry->state == Neighbors::State::stale);
    assert(neighbors.resolve(source, 31 * Neighbors::second) == entry &&
           entry->state == Neighbors::State::delay);
    for (unsigned time = 36; time <= 39; ++time)
        neighbors.tick(time * Neighbors::second, probe, failure);
    assert(unicast == 3 && failed == 1 && !entry->usable());
    neighbors.clear();
    assert(!neighbors.find(source) && neighbors.deadline() == UINT64_MAX);
}

void neighbor_growth() {
    Neighbors neighbors;
    const internet::Mac mac{{0x52, 0x54, 0, 0, 0, 1}};
    constexpr uint64_t second = Neighbors::second;
    auto peer = [](unsigned ordinal) {
        auto address = source;
        address.bytes[14] = ordinal >> 8;
        address.bytes[15] = ordinal;
        return address;
    };

    const auto* first = neighbors.resolve(peer(0), 0);
    assert(first);
    for (unsigned i = 1; i < 1024; ++i)
        assert(neighbors.resolve(peer(i), 0));
    assert(neighbors.find(peer(0)) == first);
    assert(!neighbors.resolve(peer(1024), 0)); // All entries have unresolved work.
    unsigned initial_probes = 0;
    while (!neighbors.deadline()) {
        const auto before = initial_probes;
        neighbors.tick(0, [&](auto...) { ++initial_probes; }, [](auto...) { assert(false); });
        assert(initial_probes > before && initial_probes - before < 1024);
    }
    assert(initial_probes == 1024);

    for (unsigned i = 1; i < 1024; ++i)
        neighbors.learn(peer(i), mac, false, 0);
    assert(!neighbors.resolve(peer(1024), 4 * second)); // Learned entries are still recent.
    assert(neighbors.resolve(peer(1024), 5 * second));
    assert(neighbors.find(peer(0)) == first);
    unsigned reclaimed = 0;
    for (unsigned i = 1; i < 1024; ++i)
        reclaimed += neighbors.find(peer(i)) == nullptr;
    assert(reclaimed == 512);

    unsigned probes = 0, failures = 0;
    for (unsigned i = 5; i <= 10; ++i) {
        neighbors.tick(i * second,
                       [&](Address, bool directed, internet::Mac) {
                           assert(!directed);
                           ++probes;
                       },
                       [&](Address) { ++failures; });
    }
    assert(probes == 5 && failures == 2);
    assert(neighbors.deadline() == 60 * second && !neighbors.find(peer(0)));
    neighbors.clear();

    neighbors.learn(peer(0), mac, false, 11 * second);
    assert(neighbors.deadline() == 71 * second);
    neighbors.tick(71 * second, [](auto...) { assert(false); }, [](auto...) { assert(false); });
    assert(!neighbors.find(peer(0)) && neighbors.deadline() == UINT64_MAX);
}

void link_configuration() {
    Configuration config;
    const internet::Mac mac{{0x52, 0x54, 0, 0, 0, 1}};
    assert(config.initialize(mac, 0, 0));
    Address selected;
    assert(!config.source(all_routers, selected));
    unsigned probes = 0, solicitations = 0, changes = 0;
    auto probe = [&](Address candidate) {
        assert(candidate == link_local(mac));
        ++probes;
        return true;
    };
    auto solicit = [&](Address address) {
        assert(address.link_local());
        ++solicitations;
        return true;
    };
    auto changed = [&] { ++changes; };
    config.tick(0, probe, solicit, changed);
    assert(probes == 1 && !solicitations);
    config.tick(Configuration::second, probe, solicit, changed);
    assert(changes == 1 && solicitations == 1 && config.source(all_routers, selected));
    Discovery router;
    router.type = 134;
    router.router_lifetime = 60;
    assert(router.prefixes.append({source.network(64), 10000, 1000, 64, true, true}));
    Address gateway{{0xfe, 0x80, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1}};
    assert(config.advertise(gateway, router, Configuration::second));
    Address global = source.network(64), iid = link_local(mac);
    memcpy(global.bytes + 8, iid.bytes + 8, 8);
    assert(config.find(global)->state == Configuration::State::tentative);
    auto any_probe = [&](Address candidate) {
        assert(candidate == global);
        ++probes;
        return true;
    };
    config.tick(Configuration::second, any_probe, solicit, changed);
    config.tick(2 * Configuration::second, any_probe, solicit, changed);
    assert(config.source(target, selected) && selected == global);
    Address next;
    assert(config.route(target, next, 2 * Configuration::second) && next == target);
    Address remote{{0x20, 1, 0xd, 0xb8, 0, 2}};
    assert(config.route(remote, next, 2 * Configuration::second) && next == gateway);
    router.prefixes[0].valid = router.prefixes[0].preferred = 0;
    assert(config.advertise(gateway, router, 3 * Configuration::second));
    assert(config.find(global)->state == Configuration::State::deprecated &&
           config.find(global)->valid == 7203 * Configuration::second);
    assert(!config.on_link(target, 3 * Configuration::second));
    config.tick(64 * Configuration::second, any_probe, solicit, changed);
    assert(!config.route(remote, next, 64 * Configuration::second));
    config.tick(7203 * Configuration::second, any_probe, solicit, changed);
    assert(!config.find(global));

    Configuration duplicate;
    assert(duplicate.initialize(mac, 0, 0));
    Discovery conflict;
    conflict.type = 135;
    conflict.target = link_local(mac);
    assert(duplicate.duplicate(conflict) && !duplicate.source(all_routers, selected));
}

void configuration_growth() {
    constexpr unsigned advertised = 24;
    uint8_t message[16 + advertised * 32]{134};
    for (unsigned i = 0; i < advertised; ++i) {
        auto* option = message + 16 + i * 32;
        option[0] = 3;
        option[1] = 4;
        option[2] = 64;
        option[3] = 0xc0;
        write32(option + 4, 3600);
        write32(option + 8, 1800);
        memcpy(option + 16, source.bytes, 8);
        option[23] = i;
    }
    const Address router{{0xfe, 0x80, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1}};
    write16(message + 2, checksum(router, all_nodes, 58, {message, sizeof(message)}));
    uint8_t packet[40 + sizeof(message)];
    assert(encode(router, all_nodes, 58, 255, {message, sizeof(message)}, packet, sizeof(packet)) ==
           sizeof(packet));
    Packet value;
    Discovery ra;
    assert(decode({packet, sizeof(packet)}, value) == Decode::okay &&
           discovery(value, ra) && ra.prefixes.count == advertised);

    Configuration config;
    const internet::Mac mac{{0x52, 0x54, 0, 0, 0, 1}};
    assert(config.initialize(mac, 0, 0) && config.advertise(router, ra, 0));
    const auto learned_addresses = [&] {
        unsigned count = 0;
        config.visit([&](const Configuration::Local& local) {
            count += local.origin == Configuration::Origin::slaac;
        });
        return count;
    };
    unsigned on_link = 0;
    config.visit_routes(0, [&](Address, unsigned, Address, unsigned, uint64_t, bool) {
        ++on_link;
    });
    assert(learned_addresses() == 15 && on_link == advertised);

    constexpr unsigned manual = 64;
    for (unsigned i = 1; i <= manual; ++i) {
        auto alias = source;
        alias.bytes[14] = 1;
        alias.bytes[15] = i;
        assert(config.add(alias, 64, Configuration::Origin::manual, Configuration::never,
                          Configuration::never, 0));
        auto route = source.network(64);
        route.bytes[6] = 1;
        route.bytes[7] = i;
        assert(config.edit_route(route, 64, router, 10, false));
    }
    // Manual records can exceed the automatic ceiling. Raising it is
    // prospective, and zero permits another RA to admit all its prefixes.
    assert(config.advertise(router, ra, 0, manual + 20) && learned_addresses() == 19);
    assert(config.advertise(router, ra, 0, 1) && learned_addresses() == 19);
    assert(config.advertise(router, ra, 0, 0) && learned_addresses() == advertised);

    Configuration snapshot;
    assert(snapshot.copy_from(config));
    Multicast multicast;
    multicast.synchronize(snapshot, 0, [] { return 0; });
    unsigned reports = 0;
    auto report = [&](Address, Bytes) {
        ++reports;
        return true;
    };
    multicast.tick(router, 0, report);
    // The link and SLAAC addresses share the same solicited-node group.
    assert(reports == manual + 1);
    config.clear_manual();
    unsigned routes = 0;
    snapshot.visit_routes(0, [&](Address, unsigned, Address, unsigned, uint64_t, bool learned) {
        routes += !learned;
    });
    assert(routes == manual);
    multicast.synchronize(config, 1, [] { return 0; });
    reports = 0;
    multicast.tick(router, 1, report);
    assert(reports == manual);
}

struct LinkOutput {
    uint8_t bytes[1514]{};
    size_t length{};
    unsigned frames{}, changes{}, inputs{}, errors{}, error_code{}, error_mtu{};
    unsigned credits = UINT32_MAX;

    bool frame(internet::Bytes value) {
        if (!credits)
            return false;
        --credits;
        assert(value.size <= sizeof(bytes));
        memcpy(bytes, value.data, value.size);
        length = value.size;
        ++frames;
        return true;
    }

    uint32_t random() {
        return 0;
    }

    void changed() {
        ++changes;
    }

    void advertisement(Address, const Discovery&, uint64_t) {}

    bool input(const Packet&, uint64_t) {
        ++inputs;
        return true;
    }

    void icmp(const Packet&, uint64_t) {}

    void path_error(Address, Address, uint8_t, internet::Bytes, unsigned mtu, unsigned code) {
        ++errors;
        error_mtu = mtu;
        error_code = code;
    }
};

void link_engine() {
    LinkOutput output;
    using Engine = Owner<LinkOutput>;
    void* memory = malloc(sizeof(Engine));
    assert(memory);
    FragmentBudget budget;
    ByteBudget quotes(1024 * 1024);
    auto* owner = new (memory) Engine(output, budget, quotes);
    const internet::Mac own{{0x52, 0x54, 0, 0, 0, 1}}, peer{{0x52, 0x54, 0, 0, 0, 2}};
    assert(owner->initialize(own, 0));
    owner->tick(0);
    assert(output.frames == 2); // DAD NS and unsolicited MLD membership.
    owner->tick(Configuration::second);
    assert(output.frames == 4 && output.changes == 1); // RS and repeated MLD after DAD.
    auto& config = owner->configuration();
    assert(config.add(source, 64, Configuration::Origin::manual, Configuration::never,
                      Configuration::never, Configuration::second));
    owner->tick(Configuration::second);
    owner->tick(2 * Configuration::second);
    uint8_t datagram[64];
    const uint8_t payload[]{1, 2, 3};
    const auto length =
        encode_udp(source, target, 1000, 2000, {payload, 3}, datagram, sizeof(datagram));
    assert(!owner->send(source, target, 17, {datagram, length}, 2 * Configuration::second));
    for (unsigned i = 1; i < 32; ++i)
        assert(!owner->send(source, target, 17, {datagram, length}, 2 * Configuration::second));
    assert(owner->needs_timer_scan());
    auto frames = output.frames;
    owner->tick(2 * Configuration::second);
    assert(output.frames == frames + 1); // Resolve target while payload remains queued.
    Packet solicitation;
    assert(decode({output.bytes + 14, output.length - 14}, solicitation) == Decode::okay);
    Discovery nd;
    assert(discovery(solicitation, nd) && nd.type == 135 && nd.target == target);
    uint8_t na[64], packet[128];
    const auto na_size = encode_discovery(target, source, 136, target, peer, true, na, sizeof(na));
    const auto packet_size = encode(target, source, 58, 255, {na, na_size}, packet, sizeof(packet));
    owner->receive({own, peer, 0x86dd, {packet, packet_size}}, 2 * Configuration::second);
    owner->tick(2 * Configuration::second);
    assert(output.frames == frames + 33 && !owner->needs_timer_scan());
    assert(!owner->send(source, target, 17, {datagram, length}, 2 * Configuration::second));
    assert(!owner->needs_timer_scan()); // Reachable next hop kept its original deadline.
    Packet sent;
    Datagram udp;
    assert(decode({output.bytes + 14, output.length - 14}, sent) == Decode::okay &&
           decode_udp(sent, udp) && udp.payload.size == 3);
    // Only an actual emitted tuple may update PMTU. A forged port quote must
    // not shrink a path or notify the socket owning a different transaction.
    uint8_t error[80]{2}, error_packet[128];
    const auto quote_size = output.length - 14;
    assert(quote_size + 8 <= sizeof(error));
    memcpy(error + 8, output.bytes + 14, quote_size);
    write32(error + 4, 1280);
    error[48] ^= 1;
    write16(error + 2, checksum(target, source, 58, {error, quote_size + 8}));
    auto error_size =
        encode(target, source, 58, 64, {error, quote_size + 8}, error_packet, sizeof(error_packet));
    owner->receive({own, peer, 0x86dd, {error_packet, error_size}}, 2 * Configuration::second);
    assert(!output.errors && owner->path_mtu(target, 2 * Configuration::second) == 1500);
    error[48] ^= 1;
    write16(error + 2, 0);
    write16(error + 2, checksum(target, source, 58, {error, quote_size + 8}));
    error_size =
        encode(target, source, 58, 64, {error, quote_size + 8}, error_packet, sizeof(error_packet));
    owner->receive({own, peer, 0x86dd, {error_packet, error_size}}, 2 * Configuration::second);
    assert(output.errors == 1 && output.error_mtu == 1280 && output.error_code == EMSGSIZE);
    assert(owner->path_mtu(target, 2 * Configuration::second) == 1280);
    assert(owner->path_mtu(target, 603 * Configuration::second) == 1500);

    // Keep many destination exceptions behind one router, then change
    // the route and check that the old next hop's PMTU is not applied.
    assert(config.edit_route({}, 0, target, 0, false));
    auto distant = target;
    distant.bytes[7] = 5;
    uint8_t udp_payload[1376]{}, udp_packet[1384], packet6[96], packets6[48][48];
    const auto now = 2 * Configuration::second + 1;
    for (unsigned i = 1; i <= 48; ++i) {
        distant.bytes[15] = i;
        const auto length = encode_udp(source, distant, 1234, 5678,
                                       {udp_payload, sizeof(udp_payload)}, udp_packet,
                                       sizeof(udp_packet));
        assert(length && !owner->send(source, distant, 17, {udp_packet, length}, now));
        memcpy(packets6[i - 1], output.bytes + 14, 48);
    }
    for (unsigned i = 0; i < 48; ++i) {
        uint8_t ptb[56]{2};
        write32(ptb + 4, 1280);
        memcpy(ptb + 8, packets6[i], 48);
        write16(ptb + 2, checksum(target, source, 58, {ptb, sizeof(ptb)}));
        const auto extent =
            encode(target, source, 58, 64, {ptb, sizeof(ptb)}, packet6, sizeof(packet6));
        owner->receive({own, peer, 0x86dd, {packet6, extent}}, now);
    }
    for (unsigned i = 1; i <= 48; ++i) {
        distant.bytes[15] = i;
        assert(owner->path_mtu(distant, now) == 1280);
    }
    auto alternate = target;
    ++alternate.bytes[15];
    assert(config.edit_route({}, 0, target, 0, true) &&
           config.edit_route({}, 0, alternate, 0, false));
    assert(owner->path_mtu(distant, now) == 1500);
    const auto prior_errors = output.errors;
    owner->receive({own, peer, 0x86dd, {packet6, sizeof(packet6)}}, now);
    assert(owner->path_mtu(distant, now) == 1500 && output.errors == prior_errors);
    assert(config.edit_route({}, 0, alternate, 0, true) &&
           config.edit_route({}, 0, target, 0, false));
    assert(owner->path_mtu(distant, now) == 1280);
    assert(owner->path_mtu(distant, 603 * Configuration::second) == 1500);

    // The maximum ordinary IPv6 payload requires more than 16 fragments.
    // Simulate one NIC credit per turn and check that EAGAIN does not advance
    // the cursor, repeat offsets, or replace the fragmentation identity.
    network::configuration::Buffer<uint8_t> train;
    assert(train.reserve(UINT16_MAX));
    for (unsigned i = 0; i < UINT16_MAX; ++i)
        train.entries[i] = uint8_t(i / 251);
    assert(!owner->send(source, target, 17, {train.entries, UINT16_MAX}, now));
    unsigned offset = 0, fragment_id = 0;
    while (offset < UINT16_MAX) {
        const auto before = output.frames;
        output.credits = 1;
        owner->tick(now);
        assert(output.frames == before + 1);
        Packet piece;
        assert(decode({output.bytes + 14, output.length - 14}, piece) == Decode::fragment &&
               piece.fragment_offset == offset &&
               !memcmp(piece.payload.data, train.entries + offset, piece.payload.size));
        if (!offset)
            fragment_id = piece.identification;
        offset += piece.payload.size;
        assert(piece.identification == fragment_id && piece.more_fragments == (offset < UINT16_MAX));
    }
    assert(!owner->output_ready());
    output.credits = UINT32_MAX;

    // Feed a reassembled Echo Request larger than the old 8-KiB scratch,
    // then verify the emitted reply's entire payload and pseudo-header checksum.
    constexpr unsigned echo_bytes = 9000;
    train.entries[0] = 128;
    train.entries[1] = 0;
    write16(train.entries + 2, 0);
    write16(train.entries + 2, checksum(target, source, 58, {train.entries, echo_bytes}));
    for (unsigned at = 0; at < echo_bytes; at += 1400) {
        uint8_t fragment[8 + 1400]{58}, incoming[1500];
        const auto size = echo_bytes - at < 1400 ? echo_bytes - at : 1400;
        write16(fragment + 2, at | unsigned(at + size < echo_bytes));
        write32(fragment + 4, 421);
        memcpy(fragment + 8, train.entries + at, size);
        const auto extent = encode(target, source, 44, 64, {fragment, size + 8},
                                   incoming, sizeof(incoming));
        assert(extent);
        owner->receive({own, peer, 0x86dd, {incoming, extent}}, now);
    }
    network::configuration::Buffer<uint8_t> reply;
    assert(reply.reserve(echo_bytes));
    for (unsigned at = 0; at < echo_bytes;) {
        const auto before = output.frames;
        output.credits = 1;
        owner->tick(now);
        Packet piece;
        assert(output.frames == before + 1 &&
               decode({output.bytes + 14, output.length - 14}, piece) == Decode::fragment &&
               piece.fragment_offset == at && piece.payload.size <= echo_bytes - at);
        memcpy(reply.entries + at, piece.payload.data, piece.payload.size);
        at += piece.payload.size;
    }
    assert(!owner->output_ready() && reply.entries[0] == 129 &&
           !checksum(source, target, 58, {reply.entries, echo_bytes}) &&
           !memcmp(reply.entries + 4, train.entries + 4, echo_bytes - 4));
    output.credits = UINT32_MAX;

    // A normal full-MTU Echo Request must not inherit the smaller diagnostic
    // error-quote bound. Its complete payload and checksum survive the reply.
    uint8_t echo[1460]{128}, echo_packet[1500];
    for (unsigned i = 8; i < sizeof(echo); ++i)
        echo[i] = uint8_t(i);
    write16(echo + 2, checksum(target, source, 58, {echo, sizeof(echo)}));
    const auto echo_size =
        encode(target, source, 58, 64, {echo, sizeof(echo)}, echo_packet, sizeof(echo_packet));
    owner->receive({own, peer, 0x86dd, {echo_packet, echo_size}}, 603 * Configuration::second);
    assert(decode({output.bytes + 14, output.length - 14}, sent) == Decode::okay &&
           sent.next == 58 && sent.payload.size == sizeof(echo) && sent.payload.data[0] == 129 &&
           !checksum(sent.source, sent.destination, 58, sent.payload) &&
           !memcmp(sent.payload.data + 8, echo + 8, sizeof(echo) - 8));

    // A secondary queue does not run DAD/RS/MLD or mutate link configuration.
    // Fragment ID lanes remain disjoint even when the RNG returns one value.
    owner->control_owner(false);
    assert(owner->initialize(own, 0));
    assert(owner->partition_ids(1, 2) && !owner->partition_ids(2, 2));
    assert(owner->partition_ids(31, 32) && !owner->partition_ids(32, 32));
    frames = output.frames;
    owner->tick(3 * Configuration::second);
    assert(output.frames == frames);
    assert(!owner->configuration().find(link_local(own))->usable());
    owner->~Engine();
    free(memory);
}

void egress_pressure() {
    EgressPeer slow, ready;
    Egress queue;
    uint8_t payload[64]{};
    const auto charge = sizeof(EgressDatagram) + sizeof(payload);
    const EgressSettings settings{3 * charge, 2 * charge};
    const auto append = [&](EgressPeer& peer, unsigned value, bool resolved) {
        payload[0] = value;
        return queue.append(peer, source, target, target, 17, 64, {payload, sizeof(payload)},
                            100 + value, resolved, settings);
    };
    assert(append(slow, 0, false) && append(slow, 1, false) && !queue.front());
    const auto* accepted = append(ready, 2, true);
    assert(accepted && queue.front() == accepted);
    assert(!append(ready, 3, true) && append(slow, 4, false));
    assert(slow.bytes == 2 * charge && slow.head->data()[0] == 1);
    // Expire across both lists, then admit new work with the returned credit.
    queue.expire(102, 2);
    assert(!ready.bytes && !queue.front() && slow.bytes == charge);
    queue.ready(slow);
    assert(queue.front()->data()[0] == 4);
    queue.clear();
    assert(!slow.bytes && !queue.front() && append(ready, 5, true));
}

void fragment_reassembly() {
    using Fragments = Reassembly;
    FragmentBudget budget;
    Fragments reassembly(budget);
    uint8_t fragment[24]{17}, packet[128];
    network::configuration::Buffer<uint8_t> output;
    // A two-fragment UDP packet, with its complete eight-byte header in the first.
    fragment[3] = 1;
    write32(fragment + 4, 42);
    write16(fragment + 8, 1000);
    write16(fragment + 10, 2000);
    write16(fragment + 12, 24);
    auto size =
        encode(source, target, 44, 64, {fragment, sizeof(fragment)}, packet, sizeof(packet));
    Packet decoded;
    assert(decode({packet, size}, decoded) == Decode::fragment);
    size_t complete = 0;
    assert(reassembly.insert(decoded, 0, output, complete) ==
           Fragments::Result::pending);
    // Any overlap poisons the identity, including exact duplicate fragments.
    assert(reassembly.insert(decoded, 1, output, complete) ==
           Fragments::Result::rejected);
    reassembly.tick(60000000000ull, output, [](Bytes) { assert(false); });
    assert(reassembly.insert(decoded, 60000000001ull, output, complete) ==
           Fragments::Result::pending);
    write16(fragment + 2, 16);
    size = encode(source, target, 44, 64, {fragment, 16}, packet, sizeof(packet));
    assert(decode({packet, size}, decoded) == Decode::fragment);
    assert(reassembly.insert(decoded, 60000000002ull, output, complete) ==
           Fragments::Result::complete);
    assert(complete == 64 && output[6] == 17 && read16(output.entries + 4) == 24);
    // Only a retained first fragment can produce a timeout quote. Replaying an
    // overlapping fragment poisons the key and suppresses that notification.
    write16(fragment + 2, 1);
    write32(fragment + 4, 43);
    size = encode(source, target, 44, 64, {fragment, sizeof(fragment)}, packet, sizeof(packet));
    assert(decode({packet, size}, decoded) == Decode::fragment);
    assert(reassembly.insert(decoded, 120000000000ull, output, complete) ==
           Fragments::Result::pending);
    unsigned notifications = 0;
    auto expired = [&](Bytes quote) {
        ++notifications;
        assert(quote.size == 64 && read32(quote.data + 44) == 43 &&
               !memcmp(quote.data + 48, fragment + 8, 16));
    };
    reassembly.tick(180000000000ull, output, expired);
    assert(notifications == 1);
    write32(fragment + 4, 44);
    size = encode(source, target, 44, 64, {fragment, sizeof(fragment)}, packet, sizeof(packet));
    assert(decode({packet, size}, decoded) == Decode::fragment);
    assert(reassembly.insert(decoded, 180000000001ull, output, complete) ==
           Fragments::Result::pending);
    assert(reassembly.insert(decoded, 180000000002ull, output, complete) ==
           Fragments::Result::rejected);
    reassembly.tick(240000000001ull, output, expired);
    assert(notifications == 1);
}

void fragment_prefix_growth() {
    using Fragments = Reassembly;
    FragmentBudget budget;
    constexpr size_t prefix = 65504; // The Fragment header starts above UINT16_MAX.
    static uint8_t payload[prefix + 16]{}, packet[header_bytes + sizeof(payload)]{};
    for (size_t at = 0; at < prefix; at += 8)
        payload[at] = at + 8 == prefix ? 44 : 60;
    auto* fragment = payload + prefix;
    fragment[0] = 17;
    fragment[3] = 1;
    write32(fragment + 4, 45);
    write16(fragment + 8, 1000);
    write16(fragment + 10, 2000);
    write16(fragment + 12, 16);

    Fragments reassembly(budget);
    network::configuration::Buffer<uint8_t> output;
    size_t complete = 0;
    auto packet_size = encode(source, target, 60, 64, {payload, sizeof(payload)}, packet,
                              sizeof(packet));
    Packet decoded;
    assert(decode({packet, packet_size}, decoded) == Decode::fragment);
    assert(decoded.fragment_header == header_bytes + prefix);
    assert(reassembly.insert(decoded, 0, output, complete) == Fragments::Result::pending);
    write16(fragment + 2, 8);
    packet_size = encode(source, target, 60, 64, {payload, sizeof(payload)}, packet, sizeof(packet));
    assert(decode({packet, packet_size}, decoded) == Decode::fragment);
    assert(reassembly.insert(decoded, 1, output, complete) == Fragments::Result::complete);
    assert(complete == packet_size);
    assert(decode({output.entries, complete}, decoded) == Decode::okay &&
           decoded.next == 17 && decoded.payload.size == 16);
}

void fragment_budget_growth() {
    FragmentBudget budget;
    Reassembly first(budget), second(budget);
    network::configuration::Buffer<uint8_t> output;
    uint8_t fragment[8 + 8192]{}, packet[header_bytes + sizeof(fragment)];
    size_t assembled = 0;
    auto send = [&](Reassembly& receiver, uint32_t id, uint64_t now, size_t offset,
                    size_t length, bool more) {
        fragment[0] = 17;
        write16(fragment + 2, offset | more);
        write32(fragment + 4, id);
        for (size_t i = 0; i < length; ++i)
            fragment[8 + i] = uint8_t((offset + i) / 251);
        const auto size = encode(source, target, 44, 64, {fragment, 8 + length}, packet,
                                 sizeof(packet));
        Packet decoded;
        assert(decode({packet, size}, decoded) == Decode::fragment);
        return receiver.insert(decoded, now, output, assembled);
    };

    for (unsigned id = 0; id < 40; ++id) {
        assert(send(first, id, 0, 0, 1024, true) == Reassembly::Result::pending);
        // Equal identities on different links have independent queues.
        assert(send(second, id, 0, 0, 1024, true) == Reassembly::Result::pending);
    }
    const auto occupied = budget.used();
    budget.limit(occupied);
    assert(send(second, 40, 1, 0, 1024, true) == Reassembly::Result::full);
    assert(send(first, 0, 1, 4096, 1024, true) == Reassembly::Result::full);
    assert(budget.used() == occupied);
    // Enough backing for one new page, then fail and roll back the partial
    // reservation. The later 1-KiB fragment must still be accepted.
    budget.limit(occupied + 5000);
    assert(send(first, 0, 1, 4096, 8192, true) == Reassembly::Result::full);
    assert(budget.used() == occupied);
    second.clear();
    assert(send(first, 0, 2, 3072, 2048, true) == Reassembly::Result::pending);

    // Complete a 12-KiB datagram out of order and verify that the failed
    // admission did not remove its first fragment or change bookkeeping.
    assert(send(first, 0, 3, 11264, 1024, false) == Reassembly::Result::pending);
    for (size_t offset = 10240; offset; offset -= 1024) {
        if (offset == 4096 || offset == 3072)
            continue;
        assert(send(first, 0, 4, offset, 1024, true) ==
               (offset == 1024 ? Reassembly::Result::complete : Reassembly::Result::pending));
    }
    assert(assembled == header_bytes + 12288 && read16(output.entries + 4) == 12288);
    for (size_t i = 0; i < 12288; ++i)
        assert(output[header_bytes + i] == uint8_t(i / 251));

    unsigned quotes = 0;
    auto quote = [&](Bytes bytes) {
        assert(bytes.size == header_bytes + 8 + 1024);
        ++quotes;
    };
    const auto deadline = first.deadline();
    first.tick(deadline, output, quote);
    assert(quotes && quotes < 39 && first.deadline() == deadline);
    first.tick(deadline, output, quote);
    assert(quotes == 39 && first.deadline() == UINT64_MAX && budget.used() == 0);
}

void router_dns() {
    uint8_t message[64]{134}, packet[128];
    message[4] = 64;
    write16(message + 6, 600);
    message[16] = 25;
    message[17] = 3;
    write32(message + 20, 60);
    memcpy(message + 24, target.bytes, 16);
    message[40] = 31;
    message[41] = 3;
    write32(message + 44, 60);
    const uint8_t name[]{3, 'l', 'a', 'b', 7, 'i', 'n', 'v', 'a', 'l', 'i', 'd', 0};
    memcpy(message + 48, name, sizeof(name));
    Address router{{0xfe, 0x80, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 2}};
    write16(message + 2, checksum(router, all_nodes, 58, {message, sizeof(message)}));
    const auto length =
        encode(router, all_nodes, 58, 255, {message, sizeof(message)}, packet, sizeof(packet));
    Packet value;
    Discovery discovery_value;
    assert(decode({packet, length}, value) == Decode::okay && discovery(value, discovery_value));
    assert(discovery_value.dns.count == 1 && discovery_value.searches.count == 1);
    autoconf::RouterDns dns;
    assert(dns.advertise(router, discovery_value, 0));
    unsigned servers = 0, searches = 0;
    dns.servers(0, [&](Address address) {
        assert(address == target);
        ++servers;
    });
    dns.searches(0, [&](const resolver::Name&) { ++searches; });
    assert(servers == 1 && searches == 1 && dns.deadline() == 60 * Configuration::second);
    auto other = router;
    other.bytes[15] = 3;
    assert(dns.advertise(other, discovery_value, 0));
    discovery_value.dns[0].lifetime = discovery_value.searches[0].lifetime = 0;
    assert(dns.advertise(router, discovery_value, 1));
    servers = 0;
    dns.servers(1, [&](Address) { ++servers; });
    assert(servers == 1); // One router cannot withdraw its peer's identical server.
    assert(dns.tick(60 * Configuration::second) && dns.deadline() == UINT64_MAX);
}

void wide_router_dns() {
    constexpr unsigned servers = 12, searches = 12;
    constexpr unsigned rdnss_bytes = 8 + 16 * servers;
    constexpr unsigned dnssl_bytes = 8 + ((3 * searches + 7) / 8) * 8;
    uint8_t message[16 + rdnss_bytes + dnssl_bytes]{134}, packet[40 + sizeof(message)];
    auto* rdnss = message + 16;
    rdnss[0] = 25;
    rdnss[1] = rdnss_bytes / 8;
    write32(rdnss + 4, 600);
    for (unsigned i = 0; i < servers; ++i) {
        auto value = target;
        value.bytes[15] = i + 1;
        memcpy(rdnss + 8 + 16 * i, value.bytes, 16);
    }
    auto* dnssl = rdnss + rdnss_bytes;
    dnssl[0] = 31;
    dnssl[1] = dnssl_bytes / 8;
    write32(dnssl + 4, 600);
    for (unsigned i = 0; i < searches; ++i) {
        dnssl[8 + 3 * i] = 1;
        dnssl[9 + 3 * i] = 'a' + i;
    }
    Address router{{0xfe, 0x80}};
    router.bytes[15] = 2;
    write16(message + 2, checksum(router, all_nodes, 58, {message, sizeof(message)}));
    const auto length =
        encode(router, all_nodes, 58, 255, {message, sizeof(message)}, packet, sizeof(packet));
    Packet value;
    Discovery discovered;
    assert(decode({packet, length}, value) == Decode::okay && discovery(value, discovered));
    assert(discovered.dns.count == servers && discovered.searches.count == searches);

    autoconf::RouterDns dns;
    for (unsigned i = 0; i < 6; ++i) {
        router.bytes[15] = 2 + i;
        assert(dns.advertise(router, discovered, 0));
    }
    unsigned retained = 0;
    dns.servers(0, [&](Address) { ++retained; });
    assert(retained == 64);
    retained = 0;
    dns.searches(0, [&](const resolver::Name&) { ++retained; });
    assert(retained == 64);
    assert(dns.tick(600 * Configuration::second) && dns.deadline() == UINT64_MAX);
    assert(dns.advertise(router, discovered, 601 * Configuration::second));
}

void mld_queries() {
    Configuration config;
    config.initialize({{0x52, 0x54, 0, 0, 0, 1}}, 0, 0);
    Multicast groups;
    groups.synchronize(config, 0, [] { return 0u; });
    uint8_t report[64];
    size_t report_size = 0;
    Address destination;
    auto send = [&](Address to, internet::Bytes bytes) {
        destination = to;
        assert(bytes.size <= sizeof(report));
        memcpy(report, bytes.data, bytes.size);
        report_size = bytes.size;
        return true;
    };
    const auto source = link_local({{0x52, 0x54, 0, 0, 0, 1}});
    groups.tick(source, 0, send);
    assert(report_size == 36 && report[8] == 143 && report[16] == 4 && destination == mld_routers);
    assert(!checksum(source, destination, 58, {report + 8, report_size - 8}));
    groups.tick(source, Configuration::second, send);
    Packet query;
    query.source = link_local({{0x52, 0x54, 0, 0, 0, 2}});
    query.destination = all_nodes;
    query.hop_limit = 1;
    query.next = 58;
    query.has_router_alert = true;
    uint8_t bytes[28]{130};
    query.payload = {bytes, sizeof(bytes)};
    write16(bytes + 2, checksum(query.source, query.destination, 58, query.payload));
    assert(groups.receive(query, 2 * Configuration::second, 0));
    groups.tick(source, 2 * Configuration::second, send);
    assert(report[16] == 2); // Query response is current EXCLUDE(empty) state.
    query.payload.size = 24;
    write16(bytes + 2, 0);
    write16(bytes + 2, checksum(query.source, query.destination, 58, query.payload));
    assert(groups.receive(query, 3 * Configuration::second, 0));
    groups.tick(source, 3 * Configuration::second, send);
    assert(report_size == 32 && report[8] == 131 && destination.multicast());
}

}

extern "C" int tunix_network_ipv6_test() {
    addresses();
    udp();
    extensions();
    extension_lengths();
    discovery_messages();
    neighbor_states();
    neighbor_growth();
    link_configuration();
    configuration_growth();
    fragment_reassembly();
    egress_pressure();
    fragment_prefix_growth();
    fragment_budget_growth();
    link_engine();
    router_dns();
    wide_router_dns();
    mld_queries();
    puts("network IPv6: addresses, extension bounds, fragments and transport checksums passed");
    return 0;
}
#ifdef NETWORK_HOST_TEST
int main() {
    return tunix_network_ipv6_test();
}
#endif
