// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include "../internet/routes.hpp"
#include "../internet/wire.hpp"
#include "../configuration/shared_array.hpp"

namespace network::autoconf::dhcp4 {
using internet::Bytes;
using internet::Mac;
using internet::physical_unicast;
using internet::read16;
using internet::read32;
using internet::write16;
using internet::write32;

inline constexpr uint16_t client_port = 68, server_port = 67;
inline constexpr size_t bootp_size = 236, options_offset = bootp_size + 4;
inline constexpr size_t client_size = 300;
inline constexpr size_t maximum_reply_size = UINT16_MAX - 20 - 8; // IPv4 and UDP headers.
inline constexpr uint32_t cookie = 0x63825363;

enum class Message : uint8_t { discover = 1, offer, request, decline, ack, nak, release };
enum class Exchange { discover, select, renew, rebind, decline, release };
enum class Decode { okay, unrelated, malformed, capacity };

/** Correlates replies within an already admitted Ethernet attachment. The
 * caller checks ingress attachment, IPv4 and UDP framing before decoding. */
struct Identity {
    uint32_t xid{};
    Mac mac{};
};

/** Host-order fields used by the client encoder. `address` is the offered or
 * bound address. `server` is required for select, renew, decline and release.
 * UDP/IP encapsulation uses the exchange to select source and destination. */
struct Request {
    Identity identity{};
    Exchange exchange{};
    uint32_t address{}, server{};
    uint16_t seconds{};
};

struct Route {
    uint32_t network{}, gateway{};
    uint8_t prefix{};
};

/** Owning DHCP reply. The options are untrusted policy inputs, including the
 * offered address, gateway, DNS servers and server identity. */
struct Reply {
    Message message{};
    uint32_t address{}, server{}, mask{};
    uint32_t lifetime{}, t1{}, t2{}; ///< Seconds. Zero T1/T2 use the defaults.
    uint16_t mtu{};                  ///< Zero means no MTU option.
    bool has_mask{}, classless{};
    configuration::SharedArray<uint32_t> dns;
    configuration::Buffer<uint32_t> routers;
    configuration::Buffer<Route> routes;
};

/** Encode one fixed-size BOOTREQUEST with a stable Ethernet client identifier.
 * Failure leaves destination untouched. The caller sends only on its own link. */
inline size_t encode(const Request& request, uint8_t* destination, size_t capacity) {
    if (!destination || capacity < client_size || !request.identity.mac.unicast())
        return 0;
    const auto exchange = request.exchange;
    const bool discovering = exchange == Exchange::discover;
    const bool selecting = exchange == Exchange::select;
    const bool renewing = exchange == Exchange::renew;
    const bool rebinding = exchange == Exchange::rebind;
    const bool declining = exchange == Exchange::decline;
    const bool releasing = exchange == Exchange::release;
    if (!(discovering || selecting || renewing || rebinding || declining || releasing))
        return 0;
    const bool has_server = selecting || renewing || declining || releasing;
    if ((discovering ? request.address != 0 : !physical_unicast(request.address)) ||
        (has_server ? !physical_unicast(request.server) : request.server != 0))
        return 0;

    memset(destination, 0, client_size);
    destination[0] = 1; // BOOTREQUEST
    destination[1] = 1; // Ethernet
    destination[2] = 6;
    write32(destination + 4, request.identity.xid);
    write16(destination + 8, request.seconds);
    if (discovering || selecting)
        write16(destination + 10, 0x8000); // Client cannot yet receive IP unicast.
    if (renewing || rebinding || releasing)
        write32(destination + 12, request.address); // ciaddr
    memcpy(destination + 28, request.identity.mac.bytes, 6);
    write32(destination + bootp_size, cookie);

    auto* out = destination + options_offset;
    const auto message = discovering ? Message::discover
                         : declining ? Message::decline
                         : releasing ? Message::release
                                     : Message::request;
    *out++ = 53;
    *out++ = 1;
    *out++ = uint8_t(message);
    *out++ = 61;
    *out++ = 7;
    *out++ = 1;
    memcpy(out, request.identity.mac.bytes, 6);
    out += 6;
    if (selecting || declining) {
        *out++ = 50;
        *out++ = 4;
        write32(out, request.address);
        out += 4;
    }
    if (selecting || declining || releasing) {
        *out++ = 54;
        *out++ = 4;
        write32(out, request.server);
        out += 4;
    }
    if (!declining && !releasing) {
        // Classless routes precede the legacy Router option in the request list.
        constexpr uint8_t parameters[]{1, 121, 3, 6, 26, 51, 58, 59};
        *out++ = 55;
        *out++ = sizeof(parameters);
        memcpy(out, parameters, sizeof(parameters));
        out += sizeof(parameters);
        *out++ = 57;
        *out++ = 2;
        write16(out, 576);
        out += 2;
    }
    *out = 255;
    return client_size;
}

namespace detail {
/** Each recognized option is concatenated in options/file/sname order. Presence
 * is separate from length so a malformed empty option cannot pass as absent. */
template <size_t Capacity> struct Option {
    uint8_t data[Capacity]{};
    size_t size{};
    bool present{};

    Decode append(Bytes bytes) {
        if (!bytes.size)
            return Decode::malformed;
        if (bytes.size > Capacity - size)
            return Decode::capacity;
        memcpy(data + size, bytes.data, bytes.size);
        size += bytes.size;
        present = true;
        return Decode::okay;
    }

    bool length(size_t expected) const {
        return !present || size == expected;
    }
};

struct Options {
    Option<1> message;
    Option<4> server, mask, lifetime, t1, t2;
    Option<2> mtu;
    Option<255> client_id;

    struct Variable {
        configuration::Buffer<uint8_t> bytes;

        Decode append(Bytes part) {
            if (!part.size)
                return Decode::malformed;
            if (part.size > SIZE_MAX - bytes.count || !bytes.reserve(bytes.count + part.size))
                return Decode::capacity;
            memcpy(bytes.entries + bytes.count, part.data, part.size);
            bytes.count += part.size;
            return Decode::okay;
        }

        Bytes span() const {
            return {bytes.entries, bytes.count};
        }
    } routers, dns, routes;

    unsigned overload{};

    Decode option(unsigned code, Bytes value, bool main) {
        switch (code) {
        case 1:
            return mask.append(value);
        case 3:
            return routers.append(value);
        case 6:
            return dns.append(value);
        case 26:
            return mtu.append(value);
        case 51:
            return lifetime.append(value);
        case 52:
            if (!main || overload || value.size != 1 || !value.data[0] || value.data[0] > 3)
                return Decode::malformed;
            overload = value.data[0];
            return Decode::okay;
        case 53:
            return message.append(value);
        case 54:
            return server.append(value);
        case 58:
            return t1.append(value);
        case 59:
            return t2.append(value);
        case 61:
            return client_id.append(value);
        case 121:
            return routes.append(value);
        default:
            return Decode::okay;
        }
    }

    Decode scan(Bytes bytes, bool main) {
        for (size_t at = 0; at < bytes.size;) {
            const auto code = bytes.data[at++];
            if (code == 0)
                continue;
            if (code == 255)
                return Decode::okay;
            if (at == bytes.size)
                return Decode::malformed;
            const auto size = bytes.data[at++];
            if (size > bytes.size - at)
                return Decode::malformed;
            const auto result = option(code, {bytes.data + at, size}, main);
            if (result != Decode::okay)
                return result;
            at += size;
        }
        return Decode::malformed; // Every used option field needs END.
    }
};

template <class Add> inline Decode addresses(Bytes bytes, Add add) {
    if (bytes.size % 4)
        return Decode::malformed;
    for (size_t at = 0; at < bytes.size; at += 4) {
        const auto address = read32(bytes.data + at);
        if (!physical_unicast(address))
            return Decode::malformed;
        if (!add(address))
            return Decode::capacity;
    }
    return Decode::okay;
}

inline Decode classless_routes(Bytes bytes, Reply& out) {
    for (size_t at = 0; at < bytes.size;) {
        const auto prefix = bytes.data[at++];
        const unsigned octets = (prefix + 7) / 8;
        if (prefix > 32 || octets + 4 > bytes.size - at)
            return Decode::malformed;
        uint32_t network = 0;
        for (unsigned i = 0; i < octets; ++i)
            network |= uint32_t(bytes.data[at++]) << (24 - 8 * i);
        const auto gateway = read32(bytes.data + at);
        at += 4;
        if (gateway && !physical_unicast(gateway))
            return Decode::malformed;
        if (!out.routes.append({network & internet::prefix_mask(prefix), gateway, prefix}))
            return Decode::capacity;
    }
    return Decode::okay;
}
}

/** Parse a correlated BOOTREPLY atomically. Unknown options are framing-checked
 * and skipped. Router, DNS and classless route storage follows the option bytes. */
inline Decode decode_reply(Bytes packet, const Identity& expected, Reply& output) {
    if (!packet.data || packet.size <= options_offset)
        return Decode::malformed;
    if (packet.size > maximum_reply_size)
        return Decode::capacity;
    const auto* p = packet.data;
    if (p[0] != 2 || p[1] != 1 || p[2] != 6 || read32(p + 4) != expected.xid ||
        memcmp(p + 28, expected.mac.bytes, 6))
        return Decode::unrelated;
    if (read32(p + bootp_size) != cookie)
        return Decode::malformed;

    detail::Options options;
    auto status = options.scan({p + options_offset, packet.size - options_offset}, true);
    if (status == Decode::okay && (options.overload & 1))
        status = options.scan({p + 108, 128}, false);
    if (status == Decode::okay && (options.overload & 2))
        status = options.scan({p + 44, 64}, false);
    if (status != Decode::okay)
        return status;
    if (!options.message.present || !options.server.present || !options.server.length(4) ||
        !options.mask.length(4) || !options.lifetime.length(4) || !options.t1.length(4) ||
        !options.t2.length(4) || !options.mtu.length(2))
        return Decode::malformed;
    if (options.client_id.present &&
        (options.client_id.size != 7 || options.client_id.data[0] != 1 ||
         memcmp(options.client_id.data + 1, expected.mac.bytes, 6)))
        return Decode::unrelated;

    Reply reply{};
    reply.message = Message(options.message.data[0]);
    if (reply.message != Message::offer && reply.message != Message::ack &&
        reply.message != Message::nak)
        return Decode::unrelated;
    reply.address = read32(p + 16); // yiaddr. The exchange checks the selected address.
    reply.server = read32(options.server.data);
    if (!physical_unicast(reply.server) || (reply.address && !physical_unicast(reply.address)) ||
        (reply.message == Message::offer && !reply.address) ||
        (reply.message == Message::nak && reply.address))
        return Decode::malformed;
    reply.has_mask = options.mask.present;
    reply.mask = read32(options.mask.data);
    reply.lifetime = read32(options.lifetime.data);
    reply.t1 = read32(options.t1.data);
    reply.t2 = read32(options.t2.data);
    reply.mtu = read16(options.mtu.data);
    if (options.mtu.present && reply.mtu < 68)
        return Decode::malformed;
    reply.classless = options.routes.bytes.count != 0;
    configuration::Buffer<uint32_t> dns;
    status = detail::addresses(options.dns.span(), [&](uint32_t address) {
        for (auto previous : dns)
            if (previous == address)
                return true;
        return dns.append(address);
    });
    if (status != Decode::okay)
        return status;
    if (!reply.dns.replace(static_cast<configuration::Buffer<uint32_t>&&>(dns)))
        return Decode::capacity;
    if (reply.classless)
        status = detail::classless_routes(options.routes.span(), reply);
    else
        status = detail::addresses(options.routers.span(), [&](uint32_t address) {
            for (auto existing : reply.routers)
                if (existing == address)
                    return true;
            return reply.routers.append(address);
        });
    if (status != Decode::okay)
        return status;
    output = static_cast<Reply&&>(reply);
    return Decode::okay;
}
}
