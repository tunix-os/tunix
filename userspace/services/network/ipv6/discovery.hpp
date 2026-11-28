#pragma once
#include "wire.hpp"
#include "../configuration/buffer.hpp"
#include "../resolver/name_list.hpp"

namespace network::ipv6 {
/** Values copied out of a validated ND message. Unknown options are skipped,
 * while zero-length options and duplicate singleton link addresses are invalid.
 * A caller never retains a pointer into untrusted packet storage. */
struct Prefix {
    Address address;
    uint32_t valid{}, preferred{};
    uint8_t length{};
    bool on_link{}, autonomous{};
};

struct Discovery {
    uint8_t type{}, current_hop_limit{};
    bool managed{}, other{}, router{}, solicited{}, override_link{};
    int8_t preference{};
    uint16_t router_lifetime{};
    uint32_t reachable{}, retransmit{}, mtu{};
    Address target;
    bool has_mac{};
    internet::Mac mac;
    network::configuration::Buffer<Prefix> prefixes;

    struct Dns {
        Address address;
        uint32_t lifetime{};
    };

    struct Search {
        resolver::Name name;
        uint32_t lifetime{};
    };

    unsigned dns_count{}, search_count{};
    Dns dns[8]{};
    Search searches[6]{};
};

/** Host-side RFC 4861 validation, including RFC 6980's prohibition of every
 * Fragment header (even atomic fragments). Destination ownership is checked by
 * the link owner before acting on an otherwise valid advertisement. */
inline bool discovery(const Packet& packet, Discovery& output) {
    const auto bytes = packet.payload;
    if (packet.next != icmp_protocol || packet.hop_limit != 255 || packet.fragmented ||
        bytes.size < 8 || bytes.data[1] ||
        checksum(packet.source, packet.destination, icmp_protocol, bytes))
        return false;
    const auto* p = bytes.data;
    Discovery result;
    result.type = p[0];
    size_t offset;
    if (result.type == 133) {
        if (!packet.source.unspecified() && !packet.source.link_local())
            return false;
        offset = 8;
    } else if (result.type == 134) {
        if (bytes.size < 16 || !packet.source.link_local())
            return false;
        result.current_hop_limit = p[4];
        result.managed = p[5] & 0x80;
        result.other = p[5] & 0x40;
        const auto preference = (p[5] >> 3) & 3;
        result.preference = preference == 1 ? 1 : preference == 3 ? -1 : 0;
        result.router_lifetime = read16(p + 6);
        result.reachable = read32(p + 8);
        result.retransmit = read32(p + 12);
        offset = 16;
    } else if (result.type == 135 || result.type == 136) {
        if (bytes.size < 24 || (!packet.source.unspecified() && !packet.source.unicast()))
            return false;
        memcpy(result.target.bytes, p + 8, 16);
        if (!result.target.unicast())
            return false;
        if (result.type == 136) {
            if (packet.source.unspecified())
                return false;
            result.router = p[4] & 0x80;
            result.solicited = p[4] & 0x40;
            result.override_link = p[4] & 0x20;
            if (packet.destination.multicast() && result.solicited)
                return false;
        } else if (packet.source.unspecified() &&
                   !(packet.destination == result.target.solicited_node())) {
            return false;
        }
        offset = 24;
    } else {
        // Redirects require route-cache and original-destination validation;
        // they are not treated as neighbor advertisements by this parser.
        return false;
    }
    bool has_mtu = false;
    while (offset < bytes.size) {
        if (bytes.size - offset < 2 || !p[offset + 1])
            return false;
        const auto kind = p[offset];
        const size_t length = size_t(p[offset + 1]) * 8;
        if (length > bytes.size - offset)
            return false;
        if ((kind == 1 && result.type != 136) || (kind == 2 && result.type == 136)) {
            if (length != 8 || result.has_mac || packet.source.unspecified())
                return false;
            memcpy(result.mac.bytes, p + offset + 2, 6);
            if (!result.mac.unicast())
                return false;
            result.has_mac = true;
        } else if (kind == 3 && result.type == 134) {
            if (length != 32 || p[offset + 2] > 128)
                return false;
            Prefix prefix;
            prefix.length = p[offset + 2];
            prefix.on_link = p[offset + 3] & 0x80;
            prefix.autonomous = p[offset + 3] & 0x40;
            prefix.valid = read32(p + offset + 4);
            prefix.preferred = read32(p + offset + 8);
            memcpy(prefix.address.bytes, p + offset + 16, 16);
            // Invalid PIO lifetimes are ignored independently of the RA.
            if (prefix.preferred <= prefix.valid && !prefix.address.multicast() &&
                !prefix.address.link_local()) {
                prefix.address = prefix.address.network(prefix.length);
                if (!result.prefixes.append(prefix))
                    return false;
            }
        } else if (kind == 25 && result.type == 134) {
            // RFC 8106 malformed DNS options do not invalidate other RA state.
            if (length >= 24 && length % 16 == 8 && result.dns_count + (length - 8) / 16 <= 8) {
                Discovery::Dns values[8];
                const unsigned count = (length - 8) / 16;
                bool valid = true;
                for (unsigned i = 0; i < count; ++i) {
                    memcpy(values[i].address.bytes, p + offset + 8 + i * 16, 16);
                    values[i].lifetime = read32(p + offset + 4);
                    valid &= values[i].address.unicast() && !values[i].address.loopback();
                }
                if (valid)
                    for (unsigned i = 0; i < count; ++i)
                        result.dns[result.dns_count++] = values[i];
            }
        } else if (kind == 31 && result.type == 134) {
            if (length >= 16) {
                Discovery::Search values[6];
                unsigned count = 0;
                const auto parsed = resolver::name_list(
                    p + offset + 8, length - 8, true, [&](const resolver::Name& name) {
                        if (count == 6)
                            return false;
                        values[count++] = {name, read32(p + offset + 4)};
                        return true;
                    });
                if (parsed == resolver::NameList::okay && result.search_count + count <= 6)
                    for (unsigned i = 0; i < count; ++i)
                        result.searches[result.search_count++] = values[i];
            }
        } else if (kind == 5 && result.type == 134) {
            if (length != 8 || has_mtu)
                return false;
            has_mtu = true;
            result.mtu = read32(p + offset + 4);
        }
        offset += length;
    }
    output = static_cast<Discovery&&>(result);
    return true;
}

/** Encode NS/NA or RS into caller-owned storage. The packet adapter supplies
 * hop-limit 255 and exact multicast Ethernet destination. DAD NS omits SLLAO. */
inline size_t encode_discovery(Address source, Address destination, uint8_t type, Address target,
                               internet::Mac mac, bool solicited, uint8_t* output,
                               size_t capacity) {
    const bool neighbor = type == 135 || type == 136;
    if ((!neighbor && type != 133) || !output || (neighbor && !target.unicast()) ||
        (type == 136 && !source.unicast()) || (!source.unspecified() && !mac.unicast()) ||
        (type == 135 && source.unspecified() && !(destination == target.solicited_node())) ||
        (type == 136 && solicited && destination.multicast()))
        return 0;
    const bool option = !source.unspecified();
    const size_t size = (neighbor ? 24 : 8) + (option ? 8 : 0);
    if (capacity < size)
        return 0;
    memset(output, 0, size);
    output[0] = type;
    if (neighbor)
        memcpy(output + 8, target.bytes, 16);
    if (type == 136)
        output[4] = 0x20 | (solicited ? 0x40 : 0); // Host, override, optional solicited.
    if (option) {
        const size_t at = neighbor ? 24 : 8;
        output[at] = type == 136 ? 2 : 1;
        output[at + 1] = 1;
        memcpy(output + at + 2, mac.bytes, 6);
    }
    write16(output + 2, checksum(source, destination, icmp_protocol, {output, size}));
    return size;
}
}
