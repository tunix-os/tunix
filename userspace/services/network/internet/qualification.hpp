// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include "transport.hpp"
#include "../qualification.hpp"
#include <new>
#include <stdlib.h>

namespace network::internet {
/** Opt-in live N3 exercise. Static addresses are fixture configuration, not a
 * normal-boot policy. Each admitted NIC has its own worker, owner and lifetime. */
inline void qualify(nic::Client& client) {
    const unsigned index = (client.mac >> 40) == 0x57 ? 1 : 0;
    const uint32_t address = 0x0a000101 + index * 256, peer = address + 1;
    const auto identity = client.lanes[0].identity();
    const Attachment attachment{1, identity.driver_instance, identity.attachment};
    const InterfaceAddress interface{attachment, address, 24, 1500};
    Mac mac;
    for (unsigned i = 0; i < 6; ++i)
        mac.bytes[i] = uint8_t(client.mac >> (i * 8));
    Owner::Routes routes;
    nic::require(routes.add_interface(interface) &&
                     routes.add_route({attachment, address & 0xffffff00, 0, 0, 24}) &&
                     routes.add_route({attachment, 0, peer, 10, 0}),
                 "Internet route configuration");
    routes.seal();
    void* storage = malloc(sizeof(Owner));
    nic::require(storage != nullptr, "Internet owner allocation");
    FragmentBudget fragments;
    ByteBudget quotes(128 * 1024);
    auto* owner = new (storage) Owner(interface, mac, routes, fragments, quotes);
    Transport transport(client);
    nic::require(transport.start(), "Internet transport registration");
    uint8_t echo[1000]{};
    echo[0] = 8;
    write16(echo + 4, 0x7475);
    write16(echo + 6, 1);
    for (size_t i = 8; i < sizeof(echo); ++i)
        echo[i] = uint8_t(i * 7);
    write16(echo + 2, checksum({echo, sizeof(echo)}));
    owner->tick(nic::Client::now());
    nic::require(owner->send(peer, 1, {echo, sizeof(echo)}, true) == Owner::Send::accepted,
                 "Internet initial echo");
    const auto deadline = nic::Client::now() + 15000000000ull;
    for (;;) {
        nic::require(transport.pump(*owner, nic::Client::now()), "Internet queue pump");
        if (owner->stats.echo_replies >= 1 && owner->stats.fragment_complete >= 2 &&
            owner->stats.errors_sent >= 2 && owner->stats.errors_received == 1 &&
            !owner->pending_count() && !owner->output() && transport.idle_tx())
            break;
        if (nic::Client::now() >= deadline) {
            dprintf(
                2,
                "network-srv: Internet timeout rx=%llu echo=%llu/%llu fragments=%llu errors=%llu/%llu malformed=%llu pending=%lu mtu=%u\n",
                (unsigned long long)owner->stats.received,
                (unsigned long long)owner->stats.echo_requests,
                (unsigned long long)owner->stats.echo_replies,
                (unsigned long long)owner->stats.fragment_complete,
                (unsigned long long)owner->stats.errors_sent,
                (unsigned long long)owner->stats.errors_received,
                (unsigned long long)owner->stats.malformed, (unsigned long)owner->pending_count(),
                owner->mtu(peer));
            nic::require(false, "Internet protocol deadline");
        }
        // Poll is bounded by the next timer tick; hints are advisory and the
        // owner always scans data before waiting. No permanent spin loop.
        pollfd event{client.fd, POLLIN, 0};
        const auto ready = poll(&event, 1, 10);
        nic::require(ready >= 0 || errno == EINTR, "Internet owner wait");
        if (ready > 0) {
            char hint;
            const auto n = recv(client.fd, &hint, 1, MSG_DONTWAIT);
            nic::require((n == 1 && !hint) || (n < 0 && (errno == EAGAIN || errno == EINTR)),
                         "Internet peer lifetime");
        }
    }
    nic::require(owner->mtu(peer) == 576, "Internet PMTU application");
    // Grow across multiple packet banks and ring pages, then withdraw live
    // idle posts. Credit reduction must work even if the wire goes quiet.
    const unsigned targets[]{128, 8, 64};
    for (unsigned target : targets) {
        transport.credits(target, 4);
        const auto limit = nic::Client::now() + 5000000000;
        do {
            const auto now = nic::Client::now();
            nic::require(now < limit && transport.pump(*owner, now), "elastic RX bank checkpoint");
            const timespec wait{0, 1000000};
            nanosleep(&wait, nullptr);
        } while (transport.funded_rx() != target);
    }
    owner->shutdown();
    nic::require(transport.retire(), "Internet transport retirement");
    owner->~Owner();
    free(storage);
    dprintf(2, "network-srv: Internet ARP/echo/errors/PMTU/fragments passed mac=%llx\n",
            (unsigned long long)client.mac);
}
}
