// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include "../ipv6/wire.hpp"
#include "../resolver/name_list.hpp"
#include "../configuration/shared_array.hpp"

namespace network::autoconf::dhcp6 {
using internet::Bytes;
using internet::read16;
using internet::read32;
using internet::write16;
using internet::write32;
using ipv6::Address;
inline constexpr uint16_t client_port = 546, server_port = 547;
// Outbound control packets fit the IPv6 minimum link MTU without fragmentation.
inline constexpr size_t maximum_message = 1280 - 40 - 8;
inline constexpr size_t binding_option_bytes = 28; // TLV header + IPv6 address + two lifetimes.

enum class Message : uint8_t {
    solicit = 1,
    advertise = 2,
    request = 3,
    renew = 5,
    rebind = 6,
    reply = 7,
    release = 8,
    decline = 9,
    information = 11
};
enum class Decode { okay, unrelated, malformed, capacity };

/** DUIDs remain opaque, including unknown future types. The Ethernet DUID-LL
 * factory gives the provider a stable identity without a writable disk cache. */
struct Duid {
    uint16_t size{};
    uint8_t bytes[130]{};

    bool valid() const {
        return size >= 3 && size <= sizeof(bytes);
    }

    bool operator==(const Duid& other) const {
        return size == other.size && size <= sizeof(bytes) && !memcmp(bytes, other.bytes, size);
    }

    static Duid ethernet(internet::Mac mac) {
        Duid out;
        if (mac.unicast()) {
            out.size = 10;
            write16(out.bytes, 3);
            write16(out.bytes + 2, 1);
            memcpy(out.bytes + 4, mac.bytes, 6);
        }
        return out;
    }
};

struct Identity {
    Duid client;
    uint32_t transaction{}, iaid{}; ///< transaction occupies only its low 24 bits.
};

struct Binding {
    Address address;
    uint32_t preferred{}, valid{}; ///< Relative seconds. UINT32_MAX means infinity.
};

/** Owns the selected IA_NA and configuration. Status applies independently at
 * message and IA scope. A valid=0 binding explicitly withdraws that address. */
struct Reply {
    Message message{};
    Duid server;
    uint16_t status{}, ia_status{};
    uint8_t preference{};
    bool has_ia{}, rapid_commit{};
    uint32_t t1{}, t2{}, information_refresh = 86400;
    uint32_t solicit_max = 3600, information_max = 3600;
    configuration::SharedArray<Binding> addresses;
    configuration::SharedArray<Address> dns;
    configuration::SharedArray<resolver::Name> searches;
};

namespace detail {
struct Option {
    uint16_t type{};
    Bytes value{};
};

/** A complete 16-bit TLV stream has no padding or sentinel. */
class Options {
    Bytes bytes_;
    size_t at_{};
    bool valid_ = true;

public:
    explicit Options(Bytes bytes) : bytes_(bytes) {}

    bool next(Option& option) {
        if (!valid_ || at_ == bytes_.size)
            return false;
        if (bytes_.size - at_ < 4) {
            valid_ = false;
            return false;
        }
        const auto* p = bytes_.data + at_;
        const auto size = read16(p + 2);
        if (size > bytes_.size - at_ - 4) {
            valid_ = false;
            return false;
        }
        option = {read16(p), {p + 4, size}};
        at_ += 4 + size;
        return true;
    }

    bool valid() const {
        return valid_;
    }
};

inline Decode duid(Bytes value, Duid& out) {
    if (value.size < 3)
        return Decode::malformed;
    if (value.size > sizeof(out.bytes))
        return Decode::capacity;
    out.size = value.size;
    memcpy(out.bytes, value.data, value.size);
    return Decode::okay;
}

inline Decode status(Bytes value, uint16_t& out) {
    if (value.size < 2)
        return Decode::malformed;
    out = read16(value.data); // Diagnostic text is framed, never exposed as a C string.
    return Decode::okay;
}

inline Decode binding(Bytes value, configuration::Buffer<Binding>& addresses) {
    if (value.size < 24)
        return Decode::malformed;
    Binding out;
    memcpy(out.address.bytes, value.data, 16);
    out.preferred = read32(value.data + 16);
    out.valid = read32(value.data + 20);
    if (!out.address.unicast() || out.address.loopback() || out.address.link_local() ||
        out.preferred > out.valid)
        return Decode::malformed;
    Options options({value.data + 24, value.size - 24});
    Option option;
    bool has_status = false;
    uint16_t code = 0;
    while (options.next(option))
        if (option.type == 13) {
            if (has_status || status(option.value, code) != Decode::okay)
                return Decode::malformed;
            has_status = true;
        }
    if (!options.valid())
        return Decode::malformed;
    if (code)
        return Decode::okay;
    for (const auto& accepted : addresses)
        if (accepted.address == out.address)
            return Decode::malformed;
    return addresses.append(out) ? Decode::okay : Decode::capacity;
}

inline Decode association(Bytes value, uint32_t iaid, Reply& out) {
    if (value.size < 12)
        return Decode::malformed;
    const bool selected = read32(value.data) == iaid;
    if (selected && out.has_ia)
        return Decode::malformed;
    // A different IAID is not this client's association. Its outer TLV is
    // already bounded; unrelated bindings do not consume our address quota.
    if (!selected)
        return Decode::okay;
    auto& reply = out;
    reply.has_ia = true;
    reply.t1 = read32(value.data + 4);
    reply.t2 = read32(value.data + 8);
    bool has_status = false;
    Options options({value.data + 12, value.size - 12});
    configuration::Buffer<Binding> addresses;
    Option option;
    while (options.next(option)) {
        Decode result = Decode::okay;
        if (option.type == 5)
            result = binding(option.value, addresses);
        else if (option.type == 13) {
            if (has_status)
                return Decode::malformed;
            has_status = true;
            result = status(option.value, reply.ia_status);
        }
        if (result != Decode::okay)
            return result;
    }
    if (!options.valid())
        return Decode::malformed;
    return reply.addresses.replace(static_cast<configuration::Buffer<Binding>&&>(addresses))
               ? Decode::okay
               : Decode::capacity;
}

inline Decode search(Bytes value, Reply& out) {
    configuration::Buffer<resolver::Name> domains;
    const auto parsed =
        resolver::name_list(value.data, value.size, false, [&](const resolver::Name& name) {
            for (const auto& previous : domains)
                if (previous == name)
                    return true;
            return domains.append(name);
        });
    if (parsed == resolver::NameList::malformed)
        return Decode::malformed;
    if (parsed == resolver::NameList::capacity ||
        !out.searches.replace(static_cast<configuration::Buffer<resolver::Name>&&>(domains)))
        return Decode::capacity;
    return Decode::okay;
}

}

/** Correlated Advertise/Reply decoder. The caller checks attachment, IPv6/UDP
 * checksums, destination and server selection. Client-facing relay envelopes
 * are outside this interface. No packet pointer survives the call. */
inline Decode decode_reply(Bytes bytes, const Identity& identity, Reply& output) {
    if (!bytes.data || bytes.size < 4)
        return Decode::malformed;
    if (bytes.size > UINT16_MAX - 8)
        return Decode::capacity;
    const auto message = Message(bytes.data[0]);
    const uint32_t transaction = uint32_t(bytes.data[1]) << 16 | read16(bytes.data + 2);
    if (transaction != identity.transaction ||
        (message != Message::advertise && message != Message::reply))
        return Decode::unrelated;
    Reply reply;
    reply.message = message;
    Duid client;
    uint32_t seen = 0;
    detail::Options options({bytes.data + 4, bytes.size - 4});
    detail::Option option;
    while (options.next(option)) {
        const auto value = option.value;
        Decode result = Decode::okay;
        unsigned bit = 0;
        switch (option.type) {
        case 1:
            bit = 1;
            result = detail::duid(value, client);
            break;
        case 2:
            bit = 2;
            result = detail::duid(value, reply.server);
            break;
        case 3:
            result = detail::association(value, identity.iaid, reply);
            break;
        case 7:
            bit = 4;
            if (value.size != 1)
                return Decode::malformed;
            reply.preference = value.data[0];
            break;
        case 13:
            bit = 8;
            result = detail::status(value, reply.status);
            break;
        case 14:
            bit = 16;
            if (value.size)
                return Decode::malformed;
            reply.rapid_commit = true;
            break;
        case 23: {
            bit = 32;
            if (!value.size || value.size % sizeof(Address))
                return Decode::malformed;
            configuration::Buffer<Address> dns;
            if (!dns.reserve(value.size / sizeof(Address)))
                return Decode::capacity;
            for (size_t offset = 0; offset < value.size; offset += sizeof(Address)) {
                Address address;
                memcpy(address.bytes, value.data + offset, sizeof(address.bytes));
                if (!address.unicast() || address.loopback())
                    return Decode::malformed;
                bool duplicate = false;
                for (const auto& previous : dns)
                    duplicate |= previous == address;
                if (!duplicate)
                    dns.append(address);
            }
            if (!reply.dns.replace(static_cast<configuration::Buffer<Address>&&>(dns)))
                return Decode::capacity;
            break;
        }
        case 24:
            bit = 64;
            result = detail::search(value, reply);
            break;
        case 32:
            bit = 128;
            if (value.size != 4)
                return Decode::malformed;
            reply.information_refresh = read32(value.data);
            if (reply.information_refresh < 600)
                reply.information_refresh = 600;
            break;
        case 82:
        case 83: {
            bit = option.type == 82 ? 256 : 512;
            if (value.size != 4)
                return Decode::malformed;
            const auto seconds = read32(value.data);
            // Out-of-range server values are ignored as required by RFC 9915.
            if (seconds >= 60 && seconds <= 86400)
                (option.type == 82 ? reply.solicit_max : reply.information_max) = seconds;
            break;
        }
        default:
            break;
        }
        if (result != Decode::okay)
            return result;
        if (seen & bit)
            return Decode::malformed;
        seen |= bit;
    }
    if (!options.valid() || (seen & 3) != 3)
        return Decode::malformed;
    if (!(client == identity.client))
        return Decode::unrelated;
    output = static_cast<Reply&&>(reply);
    return Decode::okay;
}

struct Request {
    Identity identity;
    Message message = Message::solicit;
    Duid server;
    uint16_t elapsed{}; ///< Hundredths of a second, saturated by the caller.
    configuration::SharedArray<Binding> addresses;
    bool rapid_commit{};
};

/// Renew must fit all still-valid bindings and both DUIDs in one datagram.
inline size_t lease_binding_budget(const Duid& client, const Duid& server) {
    constexpr size_t renew_options = 4 + 4 + 4 + 6 + 16 + 10;
    if (!client.valid() || !server.valid())
        return 0;
    return (maximum_message - renew_options - client.size - server.size) / binding_option_bytes;
}

/** Writes one DHCPv6 client message transactionally. RFC 9915 uses multicast
 * for renew/release too. The IPv6 adapter owns that destination and its scope. */
inline size_t encode(const Request& request, uint8_t* output, size_t capacity) {
    const auto message = request.message;
    const bool information = message == Message::information;
    const bool server = message == Message::request || message == Message::renew ||
                        message == Message::release || message == Message::decline;
    const bool retiring = message == Message::release || message == Message::decline;
    const size_t count = request.addresses.size();
    if (!output || !request.identity.client.valid() || request.identity.transaction > 0xffffff ||
        (server ? !request.server.valid() : request.server.size != 0) || (information && count) ||
        (message != Message::solicit && message != Message::request && message != Message::renew &&
         message != Message::rebind && !retiring && !information) ||
        (request.rapid_commit && message != Message::solicit))
        return 0;
    for (const auto& binding : request.addresses)
        if (!binding.address.unicast() || binding.address.link_local() ||
            binding.address.loopback() || binding.preferred > binding.valid)
            return 0;
    const size_t fixed = 4 + 4 + request.identity.client.size + 6 +
                         (server ? 4 + request.server.size : 0) + (information ? 0 : 16) +
                         (retiring ? 0 : 4 + (information ? 8 : 6)) +
                         (request.rapid_commit ? 4 : 0);
    if (count > (maximum_message - fixed) / binding_option_bytes ||
        fixed + count * binding_option_bytes > capacity)
        return 0;
    output[0] = uint8_t(message);
    output[1] = request.identity.transaction >> 16;
    write16(output + 2, request.identity.transaction);
    size_t at = 4;
    auto option = [&](unsigned tag, size_t size) {
        write16(output + at, tag);
        write16(output + at + 2, size);
        at += 4;
        auto* value = output + at;
        at += size;
        return value;
    };
    memcpy(option(1, request.identity.client.size), request.identity.client.bytes,
           request.identity.client.size);
    if (server)
        memcpy(option(2, request.server.size), request.server.bytes, request.server.size);
    write16(option(8, 2), request.elapsed);
    if (!information) {
        const auto ia_length = 12 + binding_option_bytes * count;
        auto* ia = option(3, ia_length);
        memset(ia, 0, ia_length);
        write32(ia, request.identity.iaid);
        for (size_t i = 0; i < count; ++i) {
            auto* address = ia + 12 + i * binding_option_bytes;
            write16(address, 5);
            write16(address + 2, 24);
            memcpy(address + 4, request.addresses[i].address.bytes, 16);
            write32(address + 20, request.addresses[i].preferred);
            write32(address + 24, request.addresses[i].valid);
        }
    }
    if (!retiring) {
        auto* oro = option(6, information ? 8 : 6);
        write16(oro, 23);
        write16(oro + 2, 24);
        write16(oro + 4, information ? 83 : 82);
        if (information)
            write16(oro + 6, 32);
    }
    if (request.rapid_commit)
        (void)option(14, 0);
    return at;
}
}
