// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "userspace/services/network/autoconf/dhcp6_client.hpp"
#include <assert.h>
#include <stdio.h>

namespace {
using namespace network::autoconf::dhcp6;
Identity identity;
Address address{{0x20, 1, 0xd, 0xb8, 0, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 8}};

struct Builder {
    uint8_t bytes[2 * maximum_message]{};
    size_t size = 4;

    Builder() {
        bytes[0] = unsigned(Message::reply);
        bytes[1] = 0x12;
        write16(bytes + 2, 0x3456);
    }

    uint8_t* option(unsigned type, size_t length) {
        assert(size + length + 4 <= sizeof(bytes));
        write16(bytes + size, type);
        write16(bytes + size + 2, length);
        auto* out = bytes + size + 4;
        size += 4 + length;
        return out;
    }

    void ids() {
        memcpy(option(1, identity.client.size), identity.client.bytes, identity.client.size);
        auto server = Duid::ethernet({{0x52, 0x54, 0, 4, 5, 6}});
        memcpy(option(2, server.size), server.bytes, server.size);
    }

    void association(uint32_t preferred = 100, uint32_t valid = 200, unsigned count = 1) {
        auto* ia = option(3, 12 + count * binding_option_bytes);
        write32(ia, identity.iaid);
        for (unsigned i = 0; i < count; ++i) {
            auto* entry = ia + 12 + i * binding_option_bytes;
            write16(entry, 5);
            write16(entry + 2, 24);
            memcpy(entry + 4, address.bytes, 16);
            entry[19] += i;
            write32(entry + 20, preferred);
            write32(entry + 24, valid);
        }
    }

    Decode decode(Reply& out) {
        return decode_reply({bytes, size}, identity, out);
    }
};

void messages() {
    Request request;
    request.identity = identity;
    request.rapid_commit = true;
    uint8_t bytes[maximum_message];
    memset(bytes, 0xa5, sizeof(bytes));
    assert(!encode(request, bytes, 2) && bytes[0] == 0xa5);
    const auto size = encode(request, bytes, sizeof(bytes));
    assert(size && bytes[0] == unsigned(Message::solicit) && bytes[1] == 0x12);
    network::autoconf::dhcp6::detail::Options options({bytes + 4, size - 4});
    network::autoconf::dhcp6::detail::Option option;
    unsigned count = 0;
    while (options.next(option))
        ++count;
    assert(count == 5 && options.valid());
    request.message = Message::renew;
    request.rapid_commit = false;
    assert(!encode(request, bytes, sizeof(bytes))); // Renew pins the selected server.
    request.server = identity.client;
    network::configuration::Buffer<Binding> bindings;
    assert(bindings.append({address, 100, 200}));
    assert(request.addresses.replace(static_cast<decltype(bindings)&&>(bindings)));
    assert(encode(request, bytes, sizeof(bytes)));
    request.message = Message::rebind;
    assert(!encode(request, bytes, sizeof(bytes))); // Rebind omits server identity.
    request.server = {};
    assert(encode(request, bytes, sizeof(bytes)));
}

void replies() {
    Builder message;
    message.ids();
    message.association();
    memcpy(message.option(23, 16), address.bytes, 16);
    const uint8_t domain[]{3, 'l', 'a', 'n', 0};
    memcpy(message.option(24, sizeof(domain)), domain, sizeof(domain));
    Reply reply;
    assert(message.decode(reply) == Decode::okay && reply.has_ia && reply.addresses.size() == 1 &&
           reply.addresses[0].address == address && reply.dns.size() == 1 &&
           reply.searches.size() == 1);
    for (size_t size = 0; size < message.size; ++size) {
        Reply untouched;
        untouched.preference = 123;
        const auto result = decode_reply({message.bytes, size}, identity, untouched);
        // A prefix ending at a complete optional TLV is independently valid.
        assert(result == Decode::okay || untouched.preference == 123);
    }
    message.bytes[1] ^= 1;
    assert(message.decode(reply) == Decode::unrelated);
    message.bytes[1] ^= 1;
    message.association();
    assert(message.decode(reply) == Decode::malformed);
    Builder malformed;
    malformed.ids();
    malformed.association(201, 200);
    assert(malformed.decode(reply) == Decode::malformed);
    Builder compressed;
    compressed.ids();
    auto* name = compressed.option(24, 2);
    name[0] = 0xc0;
    name[1] = 0;
    assert(compressed.decode(reply) == Decode::malformed);
    Builder refresh;
    refresh.ids();
    write32(refresh.option(32, 4), 1);
    write32(refresh.option(82, 4), 2); // Invalid max-RT is ignored, not trusted.
    assert(refresh.decode(reply) == Decode::okay && reply.information_refresh == 600 &&
           reply.solicit_max == 3600);
}

void wide_dns_options() {
    Builder message;
    message.ids();
    message.association();
    constexpr unsigned servers = 19, domains = 12;
    auto* dns = message.option(23, servers * sizeof(Address));
    for (unsigned i = 0; i < servers; ++i) {
        memcpy(dns + i * sizeof(Address), address.bytes, sizeof(Address));
        dns[(i + 1) * sizeof(Address) - 1] = i + 1;
    }
    auto* search = message.option(24, 3 * domains);
    for (unsigned i = 0; i < domains; ++i) {
        search[i * 3] = 1;
        search[i * 3 + 1] = 'a' + i;
        search[i * 3 + 2] = 0;
    }
    // Receive capacity follows the input datagram. The separate transmit
    // budget can still hold every associated address in a Renew.
    message.option(1000, maximum_message);
    Lease lease;
    {
        Reply reply;
        assert(message.decode(reply) == Decode::okay);
        assert(reply.dns.size() == servers && reply.searches.size() == domains);
        assert(make_lease(reply, false, 0, lease));
    }
    assert(lease.dns[servers - 1].bytes[15] == servers);
    assert(lease.searches[domains - 1].data()[1] == 'a' + domains - 1);
}

void leases() {
    Builder message;
    message.ids();
    message.association();
    Reply reply;
    assert(message.decode(reply) == Decode::okay);
    Lease lease;
    assert(make_lease(reply, false, 10 * second, lease));
    assert(lease.addresses.size() == 1 && lease.renew_at == 60 * second &&
           lease.rebind_at == 90 * second && lease.addresses[0].preferred_until == 110 * second &&
           lease.addresses[0].valid_until == 210 * second);
    reply.t1 = 100;
    reply.t2 = 50;
    assert(!make_lease(reply, false, 10 * second, lease) && lease.renew_at == 60 * second);
    Builder infinite;
    infinite.ids();
    infinite.association(UINT32_MAX, UINT32_MAX);
    assert(infinite.decode(reply) == Decode::okay);
    assert(make_lease(reply, false, 10 * second, lease) && lease.deadline() == never);
    Builder withdrawal;
    withdrawal.ids();
    withdrawal.association(0, 0);
    assert(withdrawal.decode(reply) == Decode::okay);
    assert(make_lease(reply, false, 10 * second, lease) &&
           lease.addresses[0].valid_until == 10 * second);
    assert(make_lease(reply, true, 10 * second, lease) && !lease.addresses.size() &&
           lease.information_until == 86410 * second);
    assert(!make_lease(reply, true, never - 1, lease));
}

struct Link {
    Request last;
    Lease publication;
    unsigned sends{}, changes{};
    bool accepting = true;

    uint32_t random() {
        return 42;
    }

    bool send(const Request& value) {
        uint8_t bytes[maximum_message];
        assert(encode(value, bytes, sizeof(bytes)));
        last = value;
        ++sends;
        return accepting;
    }

    bool change(const Lease* value) {
        publication = value ? *value : Lease{};
        ++changes;
        return true;
    }
};

void client() {
    Client client;
    Link link;
    client.configure(Mode::addresses, identity.client, identity.iaid, 0, 0);
    assert(client.state() == State::soliciting);
    client.tick(link, 0);
    assert(link.last.message == Message::solicit && link.last.rapid_commit);
    Builder message;
    message.ids();
    message.association(100, 200);
    Reply offer;
    assert(message.decode(offer) == Decode::okay);
    offer.message = Message::advertise;
    offer.preference = 255;
    client.receive(offer, second / 2, 0);
    client.tick(link, second / 2);
    assert(client.state() == State::requesting && link.last.message == Message::request &&
           link.last.server == offer.server && link.last.addresses.size() == 1);
    offer.message = Message::reply;
    client.receive(offer, second, 0);
    assert(client.state() == State::publishing);
    client.tick(link, second);
    assert(link.changes == 1 && link.publication.addresses.size() == 1);
    assert(client.complete(true, {}, second) && client.state() == State::bound);
    client.tick(link, 51 * second);
    assert(client.state() == State::renewing && link.last.message == Message::renew);
    client.tick(link, 81 * second);
    assert(client.state() == State::rebinding && link.last.message == Message::rebind &&
           !link.last.server.size);
    client.tick(link, 201 * second);
    assert(client.state() == State::publishing && !link.publication.addresses.size());
    assert(client.complete(true, {}, 201 * second));
    client.tick(link, 202 * second);
    assert(client.state() == State::soliciting);
    offer.rapid_commit = true;
    client.receive(offer, 203 * second, 0);
    client.tick(link, 203 * second);
    assert(client.complete(true, {}, 203 * second));
    assert(client.release(204 * second, 7));
    for (unsigned i = 0; i < 4 && client.state() != State::publishing; ++i)
        client.tick(link, client.deadline());
    assert(client.state() == State::publishing && !link.publication.addresses.size() &&
           client.complete(true, {}, 220 * second) && client.state() == State::disabled);

    Client information;
    Link info;
    information.configure(Mode::information, identity.client, identity.iaid, 0, 0);
    information.tick(info, 0);
    assert(info.last.message == Message::information);
    offer.has_ia = false;
    offer.addresses.reset();
    information.receive(offer, second, 0);
    information.tick(info, second);
    assert(information.complete(true, {}, second));
    assert(information.deadline() == 86401 * second);
}

void wide_association() {
    constexpr unsigned count = 37;
    Builder message;
    message.ids();
    message.association(100, 200, count);
    Reply reply;
    assert(message.decode(reply) == Decode::okay && reply.addresses.size() == count);
    reply.rapid_commit = true;
    {
        Client client;
        Link link;
        client.configure(Mode::addresses, identity.client, identity.iaid, 0, 0);
        client.tick(link, 0);
        client.receive(reply, second, 0);
        client.tick(link, second);
        assert(link.publication.addresses.size() == count);
        network::configuration::Buffer<Address> duplicate;
        const auto conflict = reply.addresses[count - 1].address;
        assert(duplicate.append(conflict));
        assert(client.complete(false, static_cast<decltype(duplicate)&&>(duplicate), second));
        client.tick(link, second);
        assert(link.last.message == Message::decline && link.last.addresses.size() == 1 &&
               link.last.addresses[0].address == conflict);
    }
    Client client;
    Link link;
    client.configure(Mode::addresses, identity.client, identity.iaid, 0, 0);
    client.tick(link, 0);
    client.receive(reply, second, 0);
    client.tick(link, second);
    assert(client.complete(true, {}, second));
    assert(client.renew(2 * second, 1));
    client.tick(link, 2 * second);
    assert(link.last.message == Message::renew && link.last.addresses.size() == count);
    Builder withdrawal;
    withdrawal.ids();
    withdrawal.association(0, 0);
    assert(withdrawal.decode(reply) == Decode::okay);
    client.receive(reply, 3 * second, 0);
    client.tick(link, 3 * second);
    assert(link.publication.addresses.size() == count - 1 &&
           !(link.publication.addresses[0].address == address));
    assert(client.complete(true, {}, 3 * second));
    assert(client.lease().addresses.size() == count - 1);
}

}

extern "C" int tunix_network_dhcp6_test() {
    identity = {Duid::ethernet({{0x52, 0x54, 0, 1, 2, 3}}), 0x123456, 7};
    messages();
    replies();
    wide_dns_options();
    leases();
    client();
    wide_association();
    puts("network DHCPv6: message framing, identity, IA_NA, DNS and lease timers passed");
    return 0;
}
#ifdef NETWORK_HOST_TEST
int main() {
    return tunix_network_dhcp6_test();
}
#endif
