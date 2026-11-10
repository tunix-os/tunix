#include "userspace/services/network/autoconf/dhcp4_lease.hpp"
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
        assert(encode({client, c.exchange, c.ip, c.peer, 17}, packet, sizeof(packet)) == client_size);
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
    const uint8_t options[]{53, 1, 5, 54, 4, 192, 0, 2, 1, 1, 4, 255, 255, 255, 0,
                            51, 4, 0, 0, 0, 80};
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
    assert(reply.dns_count == 2 && reply.dns[0] == 0xc0000235 && reply.dns[1] == 0xc6336435);
    assert(reply.classless && !reply.router_count && reply.route_count == 2);
    assert(reply.routes[0].prefix == 0 && reply.routes[0].gateway == server);
    assert(reply.routes[1].prefix == 25 && reply.routes[1].network == 0xcb007180 &&
           !reply.routes[1].gateway);

    // Removing END from either the main or overloaded field invalidates the
    // entire reply. Prefixes can end inside a header or an option body.
    for (size_t size = 0; size < packet.end; ++size) {
        Reply untouched{Message::nak};
        assert(decode_reply({packet.bytes, size}, client, untouched) != Decode::okay);
        assert(untouched.message == Message::nak);
    }
    packet.bytes[44 + sizeof(sname) - 1] = 0;
    assert(packet.decode(reply) == Decode::malformed && reply.message == Message::ack);
}

void rejected_replies() {
    Reply reply{Message::nak};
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
    uint8_t oversized_dns[39]{6, 36};
    oversized_dns[38] = 255;
    p.append(oversized_dns);
    assert(p.decode(reply) == Decode::capacity);
    assert(reply.message == Message::nak);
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
    assert(lease.route_count == 2 && lease.routes[0].gateway == server &&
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
}

extern "C" int tunix_network_dhcp4_test() {
    request_fields();
    overloaded_reply();
    rejected_replies();
    leases();
    puts("network DHCPv4: wire framing, identity, route options and lease deadlines passed");
    return 0;
}

#ifdef NETWORK_HOST_TEST
int main() {
    return tunix_network_dhcp4_test();
}
#endif
