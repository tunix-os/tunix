// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "userspace/services/network/autoconf/dhcp4_lease.hpp"
#include "userspace/services/network/autoconf/dhcp4_client.hpp"
#include "userspace/services/network/autoconf/dhcp4_link.hpp"
#include <assert.h>
#include <stdio.h>

namespace {
using namespace network::autoconf::dhcp4;
constexpr Identity client{0x13245768, {{0x52, 0x54, 0, 0x12, 0x34, 0x56}}};
constexpr uint32_t address = 0xc0000205, server = 0xc0000201;

void request_fields() {
    struct Case {
        Exchange exchange;
        uint32_t ip, peer, ciaddr, requested, server_id;
        uint8_t type;
        uint16_t flags;
    };

    constexpr Case cases[]{
        {Exchange::discover, 0, 0, 0, 0, 0, 1, 0x8000},
        {Exchange::select, address, server, 0, address, server, 3, 0x8000},
        {Exchange::renew, address, server, address, 0, 0, 3, 0},
        {Exchange::rebind, address, 0, address, 0, 0, 3, 0},
        {Exchange::decline, address, server, 0, address, server, 4, 0},
        {Exchange::release, address, server, address, 0, server, 7, 0},
    };
    for (const auto& c : cases) {
        uint8_t packet[client_size + 1];
        memset(packet, 0xa5, sizeof(packet));
        assert(encode({client, c.exchange, c.ip, c.peer, 17}, packet, sizeof(packet)) ==
               client_size);
        assert(packet[0] == 1 && packet[1] == 1 && packet[2] == 6 && packet[3] == 0);
        assert(read32(packet + 4) == client.xid && read16(packet + 8) == 17);
        assert(read16(packet + 10) == c.flags && read32(packet + 12) == c.ciaddr);
        assert(!memcmp(packet + 28, client.mac.bytes, 6));
        assert(read32(packet + 236) == 0x63825363);
        assert(packet[240] == 53 && packet[241] == 1 && packet[242] == c.type);
        assert(packet[243] == 61 && packet[244] == 7 && packet[245] == 1);
        assert(!memcmp(packet + 246, client.mac.bytes, 6));
        const bool parameters = c.type == 1 || c.type == 3;
        uint32_t requested = 0, server_id = 0;
        bool request_list = false, maximum = false;
        size_t at = 252;
        while (at < client_size && packet[at] != 255) {
            const auto tag = packet[at++];
            assert(at < client_size);
            const auto length = packet[at++];
            assert(length <= client_size - at);
            if (tag == 50 || tag == 54) {
                assert(length == 4);
                (tag == 50 ? requested : server_id) = read32(packet + at);
            } else if (tag == 55) {
                assert(length >= 3 && packet[at + 1] == 121 && packet[at + 2] == 3);
                request_list = true;
            } else if (tag == 57) {
                assert(length == 2 && read16(packet + at) == 576);
                maximum = true;
            } else
                assert(false);
            at += length;
        }
        assert(at < client_size && requested == c.requested && server_id == c.server_id);
        assert(request_list == parameters && maximum == parameters);
        while (++at < client_size)
            assert(!packet[at]);
        assert(packet[client_size] == 0xa5);
    }

    uint8_t untouched[client_size]{0xa5};
    assert(!encode({client, Exchange::select, address, 0}, untouched, sizeof(untouched)));
    assert(!encode({client, Exchange::discover}, untouched, client_size - 1));
    assert(untouched[0] == 0xa5);
}

struct Packet {
    uint8_t bytes[512]{};
    size_t end = 240;

    Packet() {
        bytes[0] = 2;
        bytes[1] = 1;
        bytes[2] = 6;
        write32(bytes + 4, client.xid);
        write32(bytes + 16, address);
        memcpy(bytes + 28, client.mac.bytes, 6);
        write32(bytes + 236, 0x63825363);
    }

    template <size_t N> void append(const uint8_t (&options)[N]) {
        assert(end + N <= sizeof(bytes));
        memcpy(bytes + end, options, N);
        end += N;
    }

    Decode decode(Reply& out) const {
        return decode_reply({bytes, end}, client, out);
    }
};

Packet ack_header() {
    Packet p;
    const uint8_t options[]{53,  1,   5,   54, 4,  192, 0, 2, 1, 1, 4,
                            255, 255, 255, 0,  51, 4,   0, 0, 0, 80};
    p.append(options);
    return p;
}

void overloaded_reply() {
    auto packet = ack_header();
    const uint8_t options[]{52, 1, 3, 6, 3, 192, 0, 2, 121, 2, 0, 192, 255};
    const uint8_t file[]{6, 3, 53, 198, 51, 121, 5, 0, 2, 1, 25, 203, 255};
    const uint8_t sname[]{6, 2, 100, 53, 121, 7, 0, 113, 0xff, 0, 0, 0, 0, 255};
    packet.append(options);
    memcpy(packet.bytes + 108, file, sizeof(file));
    memcpy(packet.bytes + 44, sname, sizeof(sname));
    Reply reply;
    assert(packet.decode(reply) == Decode::okay);
    assert(reply.message == Message::ack && reply.server == server && reply.address == address);
    assert(reply.lifetime == 80 && reply.has_mask && reply.mask == 0xffffff00);
    assert(reply.dns.size() == 2 && reply.dns[0] == 0xc0000235 && reply.dns[1] == 0xc6336435);
    assert(reply.classless && !reply.routers.count && reply.routes.count == 2);
    assert(reply.routes[0].prefix == 0 && reply.routes[0].gateway == server);
    assert(reply.routes[1].prefix == 25 && reply.routes[1].network == 0xcb007180 &&
           !reply.routes[1].gateway);

    // Removing END from either the main or overloaded field invalidates the
    // entire reply. Prefixes can end inside a header or an option body.
    for (size_t size = 0; size < packet.end; ++size) {
        Reply untouched{};
        untouched.message = Message::nak;
        assert(decode_reply({packet.bytes, size}, client, untouched) != Decode::okay);
        assert(untouched.message == Message::nak);
    }
    packet.bytes[44 + sizeof(sname) - 1] = 0;
    assert(packet.decode(reply) == Decode::malformed && reply.message == Message::ack);
}

void rejected_replies() {
    Reply reply{};
    reply.message = Message::nak;
    auto p = ack_header();
    const uint8_t end[]{255};
    p.append(end);
    auto unrelated = client;
    unrelated.xid++;
    assert(decode_reply({p.bytes, p.end}, unrelated, reply) == Decode::unrelated);
    unrelated = client;
    unrelated.mac.bytes[5]++;
    assert(decode_reply({p.bytes, p.end}, unrelated, reply) == Decode::unrelated);

    p = ack_header();
    const uint8_t wrong_client[]{61, 7, 1, 0x52, 0x54, 0, 0x12, 0x34, 0xff, 255};
    p.append(wrong_client);
    assert(p.decode(reply) == Decode::unrelated);

    p = ack_header();
    const uint8_t duplicate_server[]{54, 4, 192, 0, 2, 99, 255};
    p.append(duplicate_server);
    assert(p.decode(reply) != Decode::okay);

    p = ack_header();
    const uint8_t invalid_route[]{121, 5, 33, 192, 0, 2, 1, 255};
    p.append(invalid_route);
    assert(p.decode(reply) == Decode::malformed);

    p = ack_header();
    const uint8_t invalid_dns[]{6, 3, 192, 0, 2, 255};
    p.append(invalid_dns);
    assert(p.decode(reply) == Decode::malformed);

    p = ack_header();
    const uint8_t invalid_dns_address[]{6, 4, 224, 0, 0, 53, 255};
    p.append(invalid_dns_address);
    assert(p.decode(reply) == Decode::malformed);
    assert(reply.message == Message::nak);
}

void wide_dns_options() {
    auto packet = ack_header();
    constexpr unsigned count = 23;
    uint8_t encoded[count * 4]{};
    for (unsigned i = 0; i < count; ++i)
        write32(encoded + i * 4, 0xc6336401 + i);
    uint8_t first[23]{6, 21}, second[sizeof(encoded) - 21 + 3]{6, sizeof(encoded) - 21};
    memcpy(first + 2, encoded, 21);
    memcpy(second + 2, encoded + 21, sizeof(encoded) - 21);
    second[sizeof(second) - 1] = 255;
    packet.append(first);
    packet.append(second);
    Lease lease;
    {
        Reply reply;
        assert(packet.decode(reply) == Decode::okay && reply.dns.size() == count);
        assert(make_lease(reply, address, false, 0, 0, lease));
    }
    assert(lease.dns.size() == count && lease.dns[count - 1] == 0xc6336401 + count - 1);
}

void wide_route_options() {
    constexpr unsigned count = 24;
    auto packet = ack_header();
    uint8_t encoded[count * 9]{};
    for (unsigned i = 0; i < count; ++i) {
        auto* route = encoded + i * 9;
        route[0] = 32;
        write32(route + 1, 0xcb007100 + i);
        write32(route + 5, server);
    }
    // RFC 3396 allows a route record to cross option fragment boundaries.
    uint8_t first[109]{121, 107}, second[112]{121, sizeof(encoded) - 107};
    memcpy(first + 2, encoded, 107);
    memcpy(second + 2, encoded + 107, sizeof(encoded) - 107);
    second[sizeof(second) - 1] = 255;
    packet.append(first);
    packet.append(second);
    Reply reply;
    Lease lease;
    assert(packet.decode(reply) == Decode::okay && reply.routes.count == count);
    assert(make_lease(reply, address, false, 0, 0, lease) && lease.routes.size() == count);
    auto retained = lease;
    lease = {};
    assert(retained.routes[count - 1].network == 0xcb007100 + count - 1);
    assert(retained.routes[count - 1].gateway == server);

    packet = ack_header();
    uint8_t routers[3 + (count + 1) * 4]{3, (count + 1) * 4};
    for (unsigned i = 0; i < count; ++i)
        write32(routers + 2 + i * 4, server + i);
    write32(routers + 2 + count * 4, server);
    routers[sizeof(routers) - 1] = 255;
    packet.append(routers);
    assert(packet.decode(reply) == Decode::okay && reply.routers.count == count);
    assert(make_lease(reply, address, false, 0, 0, lease) && lease.routes.size() == count &&
           lease.routes[count - 1].gateway == server + count - 1);
}

void leases() {
    auto packet = ack_header();
    const uint8_t options[]{3, 8, 192, 0, 2, 1, 192, 0, 2, 2, 26, 2, 5, 220, 255};
    packet.append(options);
    Reply reply;
    assert(packet.decode(reply) == Decode::okay);
    constexpr uint64_t second = 1000000000;
    constexpr uint64_t sent = 17 * second, now = 21 * second;
    Lease lease;
    assert(make_lease(reply, address, false, sent, now, lease));
    assert(lease.address == address && lease.prefix == 24 && lease.mtu == 1500);
    assert(lease.routes.size() == 2 && lease.routes[0].gateway == server &&
           lease.routes[1].gateway == 0xc0000202);
    assert(lease.renew_at == sent + 40 * second && lease.rebind_at == sent + 70 * second &&
           lease.expires_at == sent + 80 * second);
    assert(lease.phase(lease.renew_at - 1) == LeasePhase::bound);
    assert(lease.phase(lease.renew_at) == LeasePhase::renewing);
    assert(lease.phase(lease.rebind_at) == LeasePhase::rebinding);
    assert(lease.phase(lease.expires_at) == LeasePhase::expired);
    const auto expiry = lease.expires_at;
    assert(!make_lease(reply, address, false, sent, expiry, lease));
    assert(!make_lease(reply, address + 1, false, sent, now, lease));
    assert(!make_lease(reply, address, false, now, sent, lease));
    assert(!make_lease(reply, address, false, UINT64_MAX - 2, UINT64_MAX - 1, lease));
    reply.mask = 0xff00ff00;
    assert(!make_lease(reply, address, false, sent, now, lease));
    assert(lease.expires_at == expiry);

    reply.mask = 0xffffff00;
    reply.t1 = 15;
    reply.t2 = 63;
    assert(make_lease(reply, address, false, sent, now, lease));
    assert(lease.renew_at == sent + 15 * second && lease.rebind_at == sent + 63 * second);
    reply.t2 = 4;
    assert(make_lease(reply, address, false, sent, now, lease));
    assert(lease.renew_at == sent + 40 * second && lease.rebind_at == sent + 70 * second);
    reply.t1 = reply.t2 = 0;
    reply.lifetime = UINT32_MAX - 1;
    assert(make_lease(reply, address, false, sent, now, lease));
    const uint64_t duration = (UINT32_MAX - 1) * second;
    assert(lease.rebind_at == sent + duration - duration / 8);
    reply.address = 0;
    reply.lifetime = UINT32_MAX;
    assert(!make_lease(reply, address, false, sent, now, lease));
    assert(make_lease(reply, address, true, sent, now, lease));
    assert(lease.expires_at == UINT64_MAX && lease.phase(UINT64_MAX - 1) == LeasePhase::bound);
}

struct Link {
    bool available = true;
    unsigned sends{}, probes{}, announcements{}, changes{};
    Request last{};
    Lease proposed{};

    uint32_t random() {
        return 0x87654321;
    }

    bool send(Request request, Mac hop) {
        if (!available)
            return false;
        uint8_t frame[request_frame_size];
        assert(request_frame(request, hop, frame));
        network::internet::Ethernet ethernet;
        network::internet::IPv4 ip;
        network::udp::Datagram datagram;
        using Wire = network::internet::Decode;
        assert(network::internet::ethernet({frame, sizeof(frame)}, ethernet) == Wire::okay);
        assert(network::internet::ipv4(ethernet.payload, ip) == Wire::okay && ip.dont_fragment);
        assert(network::udp::decode(ip, datagram) && datagram.source == 68 &&
               datagram.destination == 67);
        const bool initial = request.exchange == Exchange::discover ||
                             request.exchange == Exchange::select ||
                             request.exchange == Exchange::decline;
        assert(ip.source == (initial ? 0 : address));
        const bool unicast =
            request.exchange == Exchange::renew || request.exchange == Exchange::release;
        assert(ip.destination == (unicast ? request.server : broadcast_ip));
        assert(ethernet.destination == (unicast ? hop : broadcast_mac));
        last = request;
        ++sends;
        return true;
    }

    bool arp(uint32_t ip, bool announce) {
        assert(ip == address);
        uint8_t frame[arp_frame_size];
        arp_frame(client.mac, ip, announce, frame);
        network::internet::Ethernet ethernet;
        network::internet::Arp arp;
        using Wire = network::internet::Decode;
        assert(network::internet::ethernet({frame, sizeof(frame)}, ethernet) == Wire::okay);
        assert(network::internet::arp(ethernet, arp) == Wire::okay);
        assert(arp.sender_ip == (announce ? address : 0) && arp.target_ip == address);
        announce ? ++announcements : ++probes;
        return true;
    }

    bool change(const Lease* lease) {
        proposed = lease ? *lease : Lease{};
        ++changes;
        return true;
    }
};

void client_lifecycle(bool conflict) {
    Client owner;
    Link link;
    const Mac peer{{2, 1, 2, 3, 4, 5}};
    const uint64_t start = 100 * second;
    owner.configure(true, client.mac, start, client.xid);
    link.available = false;
    owner.tick(link, start);
    assert(!link.sends);
    Reply offer{};
    offer.message = Message::offer;
    offer.address = address;
    offer.server = server;
    offer.lifetime = 80;
    owner.receive(offer, peer, start, 0);
    assert(owner.state() == State::discovering);
    link.available = true;
    owner.tick(link, owner.deadline());
    assert(link.sends == 1 && link.last.exchange == Exchange::discover);
    auto now = start + second;
    owner.receive(offer, peer, now, 0);
    owner.tick(link, now);
    assert(link.last.exchange == Exchange::select && link.last.identity.xid == client.xid);
    auto packet = ack_header();
    const uint8_t end[]{255};
    packet.append(end);
    Reply ack;
    assert(packet.decode(ack) == Decode::okay);
    ack.server++;
    owner.receive(ack, peer, now, 0);
    assert(owner.state() == State::requesting);
    ack.server--;
    owner.receive(ack, peer, now, 0);
    assert(owner.state() == State::probing);
    owner.tick(link, now);
    assert(link.probes == 1 && !link.changes);
    if (conflict) {
        owner.observe_arp({1, peer, {}, 0, address}, now);
        owner.tick(link, now);
        owner.tick(link, now);
        assert(owner.state() == State::cooling && link.last.exchange == Exchange::decline);
        assert(!link.changes && owner.deadline() == now + 10 * second);
        owner.tick(link, owner.deadline());
        assert(link.last.exchange == Exchange::discover && link.last.identity.xid != client.xid);
        return;
    }

    for (unsigned i = 0; i < 3; ++i)
        owner.tick(link, owner.deadline());
    assert(link.probes == 3 && link.changes == 1 && owner.state() == State::publishing);
    assert(!owner.lease().address && link.proposed.expires_at == now + 80 * second);
    now = link.proposed.renew_at - 30 * second;
    assert(owner.complete(true, now));
    assert(!owner.complete(true, now));
    owner.tick(link, owner.deadline());
    owner.tick(link, owner.deadline());
    assert(link.announcements == 2 && owner.state() == State::bound);

    owner.tick(link, owner.lease().renew_at);
    assert(owner.state() == State::renewing && link.last.exchange == Exchange::renew);
    const auto xid = link.last.identity.xid;
    now = owner.lease().rebind_at;
    owner.tick(link, now);
    assert(owner.state() == State::rebinding && link.last.exchange == Exchange::rebind &&
           link.last.identity.xid == xid);
    ack.server++;
    owner.receive(ack, peer, now, 0);
    owner.tick(link, now);
    assert(owner.state() == State::publishing && link.proposed.server == server + 1 &&
           link.changes == 2 && link.probes == 3);
    assert(owner.complete(true, now));
    now = owner.lease().expires_at;
    owner.tick(link, now);
    assert(owner.state() == State::withdrawing && !link.proposed.address && link.changes == 3);
    assert(owner.complete(true, now));
    assert(!owner.lease().address && owner.state() == State::cooling);
}
}

extern "C" int tunix_network_dhcp4_test() {
    request_fields();
    overloaded_reply();
    wide_dns_options();
    rejected_replies();
    wide_route_options();
    leases();
    client_lifecycle(false);
    client_lifecycle(true);
    puts("network DHCPv4: wire framing, identity, route options and lease deadlines passed");
    return 0;
}

#ifdef NETWORK_HOST_TEST
int main() {
    return tunix_network_dhcp4_test();
}
#endif
