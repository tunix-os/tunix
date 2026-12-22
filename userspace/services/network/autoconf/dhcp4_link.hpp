// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include "dhcp4_wire.hpp"
#include "../udp/wire.hpp"

namespace network::autoconf::dhcp4 {
inline constexpr uint32_t broadcast_ip = UINT32_MAX;
inline constexpr Mac broadcast_mac{{255, 255, 255, 255, 255, 255}};
inline constexpr size_t request_frame_size = 14 + 20 + 8 + client_size;
inline constexpr size_t arp_frame_size = 60;

/** This path is private to the admitted link owner. It handles the source-zero
 * bootstrap exchange without widening ordinary Internet/socket admission. */
inline bool request_frame(const Request& request, Mac next_hop,
                          uint8_t (&frame)[request_frame_size]) {
    uint8_t payload[client_size];
    if (!encode(request, payload, sizeof(payload)))
        return false;
    const bool unicast =
        request.exchange == Exchange::renew || request.exchange == Exchange::release;
    const bool bound = unicast || request.exchange == Exchange::rebind;
    if (unicast && !next_hop.unicast())
        return false;
    const auto destination = unicast ? request.server : broadcast_ip;
    const auto source = bound ? request.address : 0;
    const auto mac = unicast ? next_hop : broadcast_mac;
    memcpy(frame, mac.bytes, 6);
    memcpy(frame + 6, request.identity.mac.bytes, 6);
    write16(frame + 12, 0x0800);
    auto* ip = frame + 14;
    memset(ip, 0, 20);
    ip[0] = 0x45;
    write16(ip + 2, request_frame_size - 14);
    write16(ip + 6, 0x4000); // Atomic datagram, no fragment-ID allocation.
    ip[8] = 64;
    ip[9] = 17;
    write32(ip + 12, source);
    write32(ip + 16, destination);
    write16(ip + 10, internet::checksum({ip, 20}));
    return udp::encode(source, destination, client_port, server_port, {payload, sizeof(payload)},
                       ip + 20, sizeof(frame) - 34) == 8 + sizeof(payload);
}

inline void arp_frame(Mac mac, uint32_t address, bool announce, uint8_t (&frame)[arp_frame_size]) {
    memset(frame, 0, sizeof(frame));
    memcpy(frame, broadcast_mac.bytes, 6);
    memcpy(frame + 6, mac.bytes, 6);
    write16(frame + 12, 0x0806);
    auto* arp = frame + 14;
    write16(arp, 1);
    write16(arp + 2, 0x0800);
    arp[4] = 6;
    arp[5] = 4;
    write16(arp + 6, 1);
    memcpy(arp + 8, mac.bytes, 6);
    write32(arp + 14, announce ? address : 0);
    write32(arp + 24, address);
}

inline Decode receive_reply(const internet::Ethernet& ethernet, const internet::IPv4& ip,
                            const udp::Datagram& udp, const Identity& identity, uint32_t bound,
                            Reply& reply) {
    if (udp.source != server_port || udp.destination != client_port || !ethernet.source.unicast() ||
        ethernet.source == identity.mac ||
        !(ethernet.destination == identity.mac || ethernet.destination == broadcast_mac) ||
        !ip.ttl || !ip.destination || ip.substantive_options || !physical_unicast(ip.source))
        return Decode::unrelated;
    Reply checked;
    const auto result = decode_reply(udp.payload, identity, checked);
    if (result != Decode::okay)
        return result;
    if (ip.destination != broadcast_ip && ip.destination != checked.address &&
        (!bound || ip.destination != bound))
        return Decode::unrelated;
    // A unicast IPv4 reply must also be directed to the client at L2.
    if (ip.destination != broadcast_ip && !(ethernet.destination == identity.mac))
        return Decode::unrelated;
    reply = static_cast<Reply&&>(checked);
    return Decode::okay;
}
}
