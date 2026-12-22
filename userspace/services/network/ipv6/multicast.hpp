// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include "configuration.hpp"

namespace network::ipv6 {
inline constexpr Address mld_routers{{0xff, 2, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x16}};

/** Host MLDv2 any-source memberships with MLDv1 querier compatibility. Only the
 * control owner reports; software membership filtering remains independent of
 * hardware's multicast acceptance. Report callbacks enqueue synchronously.
 * Memberships are bounded by configured addresses; applications do not get an
 * implicit arbitrary multicast subscription through this internal interface. */
class Multicast {
    struct Group {
        Address address;
        bool active{}, desired{}, seen{};
        unsigned changes{};
        uint64_t change_at = UINT64_MAX, query_at = UINT64_MAX;
    };

    network::configuration::Buffer<Group> groups_;

    static constexpr uint64_t second = Configuration::second, never = UINT64_MAX;
    uint64_t v1_until_{}, retry_at_ = never;
    unsigned robustness_ = 2;
    uint64_t query_interval_ = 125 * second;

    static uint32_t response_code(uint16_t code) {
        return code < 0x8000 ? code : uint32_t((code & 0xfff) | 0x1000) << (((code >> 12) & 7) + 3);
    }

    static uint32_t interval_code(uint8_t code) {
        return code < 128 ? code : uint32_t((code & 15) | 16) << (((code >> 4) & 7) + 3);
    }

public:
    template <class Random>
    void synchronize(const Configuration& config, uint64_t now, Random random) {
        retry_at_ = never;
        for (auto& group : groups_)
            group.seen = false;
        config.visit([&](const Configuration::Local& local) {
            if (local.state != Configuration::State::tentative && !local.usable())
                return;
            const auto address = local.address.solicited_node();
            Group* match = nullptr;
            Group* spare = nullptr;
            for (auto& group : groups_) {
                if (group.active && group.address == address) {
                    match = &group;
                    break;
                }
                if (!group.active && !spare)
                    spare = &group;
            }
            if (!match)
                match = spare;
            if (!match) {
                if (!groups_.append({})) {
                    retry_at_ = now + second / 10;
                    return;
                }
                match = &groups_[groups_.count - 1];
            }
            if (!match->active || !match->desired)
                *match = {address, true, true, true, robustness_, now + random() % second, never};
            match->seen = true;
        });
        for (auto& group : groups_) {
            if (!group.active || !group.desired || group.seen)
                continue;
            group.desired = false;
            group.changes = robustness_;
            group.change_at = now;
            group.query_at = never;
        }
    }

    bool receive(const Packet& packet, uint64_t now, uint32_t random) {
        const auto bytes = packet.payload;
        if (packet.next != 58 || packet.hop_limit != 1 || packet.fragmented ||
            !packet.has_router_alert || packet.router_alert || bytes.size < 24 || bytes.data[1] ||
            checksum(packet.source, packet.destination, 58, bytes))
            return false;
        Address group_address;
        memcpy(group_address.bytes, bytes.data + 8, 16);
        if (bytes.data[0] == 130) {
            if (!packet.source.link_local() ||
                (!group_address.unspecified() && !group_address.multicast()) ||
                !(packet.destination == (group_address.unspecified() ? all_nodes : group_address)))
                return false;
            uint64_t maximum;
            if (bytes.size == 24) {
                maximum = uint64_t(read16(bytes.data + 4)) * 1000000;
                v1_until_ = now + robustness_ * query_interval_ + maximum;
            } else {
                if (bytes.size < 28 || size_t(read16(bytes.data + 26)) * 16 != bytes.size - 28)
                    return false;
                maximum = uint64_t(response_code(read16(bytes.data + 4))) * 1000000;
                const auto robustness = bytes.data[24] & 7;
                if (robustness)
                    robustness_ = robustness;
                const auto interval = interval_code(bytes.data[25]);
                if (interval)
                    query_interval_ = uint64_t(interval) * second;
                // INCLUDE(source-list) is answered by our EXCLUDE(empty) mode;
                // the same complete any-source state satisfies both queries.
            }
            for (auto& group : groups_) {
                if (!group.active || !group.desired ||
                    (!group_address.unspecified() && !(group.address == group_address)))
                    continue;
                const auto at = now + random % (maximum + 1);
                if (at < group.query_at)
                    group.query_at = at;
                random = random * 1664525u + 1013904223u;
            }
            return true;
        }
        if (bytes.data[0] == 131 && bytes.size == 24 && now < v1_until_ &&
            (packet.source.link_local() || packet.source.unspecified()) &&
            group_address.multicast() && packet.destination == group_address) {
            for (auto& group : groups_)
                if (group.active && group.address == group_address)
                    group.query_at = never;
            return true;
        }
        return false;
    }

    template <class Send> void tick(Address source, uint64_t now, Send send) {
        if (!source.link_local() && !source.unspecified())
            return;
        for (auto& group : groups_) {
            if (!group.active || (now < group.change_at && now < group.query_at))
                continue;
            const bool change = now >= group.change_at;
            const bool v1 = now < v1_until_;
            // The IPv6 HBH header carries Router Alert before the ICMP body.
            uint8_t bytes[36]{};
            bytes[0] = 58;
            bytes[2] = 5;
            bytes[3] = 2;
            bytes[6] = 1; // Two-octet PadN.
            auto* icmp = bytes + 8;
            Address destination;
            size_t length;
            if (v1) {
                icmp[0] = group.desired ? 131 : 132;
                memcpy(icmp + 8, group.address.bytes, 16);
                destination = group.desired ? group.address : all_routers;
                length = 24;
            } else {
                icmp[0] = 143;
                write16(icmp + 6, 1);
                icmp[8] = change ? (group.desired ? 4 : 3) : 2;
                memcpy(icmp + 12, group.address.bytes, 16);
                destination = mld_routers;
                length = 28;
            }
            write16(icmp + 2, checksum(source, destination, 58, {icmp, length}));
            if (!send(destination, Bytes{bytes, length + 8})) {
                if (change)
                    group.change_at = now + second / 100;
                else
                    group.query_at = now + second / 100;
                continue;
            }
            if (change) {
                --group.changes;
                group.change_at = group.changes ? now + second : never;
                if (!group.changes && !group.desired)
                    group = {};
            } else
                group.query_at = never;
        }
    }

    uint64_t deadline() const {
        uint64_t out = retry_at_;
        for (const auto& group : groups_) {
            if (!group.active)
                continue;
            if (group.change_at < out)
                out = group.change_at;
            if (group.query_at < out)
                out = group.query_at;
        }
        return out;
    }
};
}
