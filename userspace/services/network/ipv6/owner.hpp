#pragma once
#include "configuration.hpp"
#include "neighbor.hpp"
#include "multicast.hpp"
#include "reassembly.hpp"
#include <errno.h>

namespace network::ipv6 {
/** Link-local IPv6 engine. One logical owner serializes calls, independently of
 * CPU placement. Callbacks consume borrowed private bytes before returning and
 * must not reenter this object. Neighbor admission and reassembly can grow private backing.
 * Submission success means bounded local acceptance, not physical transmission. */
template <class Output> class Owner {
    static constexpr uint64_t second = 1000000000;
    Output& output_;
    internet::Mac mac_;
    Configuration configuration_;
    Neighbors neighbors_;
    Multicast multicast_;
    Reassembly<8, 8192> reassembly_;
    configuration::Buffer<uint8_t> assembled_;
    uint8_t frame_[1514]{}, control_[8192]{};

    struct Pending {
        bool active{};
        Address source, destination, next;
        uint8_t protocol{}, hop_limit{};
        uint16_t length{};
        uint64_t until{};
        uint8_t data[1460]{};
    } pending_[16]{};

    struct Path {
        Address destination;
        uint64_t until{};
        uint16_t mtu{};
    } paths_[16]{};

    struct Sent {
        Address source, destination;
        uint64_t until{};
        uint8_t protocol{}, first[8]{};
    } sent_[32]{};

    // Cached timer scans remain valid across established TCP traffic. Queued
    // frames still get a retry when traffic indicates possible TX progress.
    bool timers_changed_ = true, pending_output_ = false;
    unsigned next_sent_{};
    bool control_owner_ = true;
    unsigned fragment_lane_{}, fragment_lanes_ = 1;
    uint32_t fragment_id_{};
    uint64_t fragment_wait_{};
    uint64_t error_epoch_{};
    unsigned errors_{};

    bool frame(Address source, Address destination, internet::Mac hop, uint8_t protocol,
               unsigned hop_limit, Bytes payload, uint64_t now, bool remember) {
        if (!hop.unicast() && !destination.multicast())
            return false;
        const auto length = encode(source, destination, protocol, hop_limit, payload, frame_ + 14,
                                   sizeof(frame_) - 14);
        if (!length)
            return false;
        memcpy(frame_, hop.bytes, 6);
        memcpy(frame_ + 6, mac_.bytes, 6);
        write16(frame_ + 12, 0x86dd);
        if (!output_.frame(Bytes{frame_, length + 14}))
            return false;
        if (remember && payload.size >= 8) {
            auto& sent = sent_[next_sent_++ % 32];
            sent = {source, destination, now + 60 * second, protocol, {}};
            memcpy(sent.first, payload.data, 8);
        }
        return true;
    }

    bool discovery_output(Address source, Address destination, uint8_t type, Address target,
                          bool solicited, internet::Mac hop, uint64_t now) {
        const auto size = encode_discovery(source, destination, type, target, mac_, solicited,
                                           control_, sizeof(control_));
        return size && frame(source, destination, hop, 58, 255, {control_, size}, now, false);
    }

    bool error_allowed(uint64_t now) {
        if (now - error_epoch_ >= second) {
            error_epoch_ = now;
            errors_ = 0;
        }
        if (errors_ == 32)
            return false;
        ++errors_;
        return true;
    }

    void error(const Packet& packet, unsigned type, unsigned code, uint32_t detail, uint64_t now,
               bool multicast = false) {
        if (!packet.source.unicast() || packet.source.loopback() ||
            (packet.destination.multicast() && !multicast) ||
            (packet.next == 58 && packet.payload.size && packet.payload.data[0] < 128) ||
            !error_allowed(now))
            return;
        Address source;
        if (!configuration_.source(packet.source, source, now))
            return;
        // Diagnostics fit the minimum-MTU packet even when the incoming
        // datagram and Echo scratch are larger.
        const auto length = packet.original.size < 1224 ? packet.original.size : 1224;
        memset(control_, 0, 8);
        control_[0] = type;
        control_[1] = code;
        write32(control_ + 4, detail);
        memcpy(control_ + 8, packet.original.data, length);
        write16(control_ + 2, checksum(source, packet.source, 58, {control_, length + 8}));
        (void)send(source, packet.source, 58, {control_, length + 8}, now);
    }

    void transport_error(const Packet& packet, uint64_t now) {
        const auto bytes = packet.payload;
        if (bytes.size < 56)
            return;
        const auto type = bytes.data[0], code = bytes.data[1];
        if ((type == 1 && code > 7) || (type == 3 && code > 1) || (type == 4 && code > 2) ||
            (type == 2 && code) || (type != 1 && type != 2 && type != 3 && type != 4))
            return;
        const auto* quote = bytes.data + 8;
        if (quote[0] >> 4 != 6)
            return;
        Address source, destination;
        memcpy(source.bytes, quote + 8, 16);
        memcpy(destination.bytes, quote + 24, 16);
        if (packet.destination != source)
            return;
        const auto* local = configuration_.find(source);
        if (!local || !local->usable() || now >= local->valid)
            return;
        // Check a bounded history of actual emitted headers. A remote claim
        // alone cannot shrink unrelated paths or fail an arbitrary endpoint.
        bool matched = false;
        for (const auto& sent : sent_)
            if (now < sent.until && sent.source == source && sent.destination == destination &&
                sent.protocol == quote[6] && !memcmp(sent.first, quote + 40, 8))
                matched = true;
        if (!matched)
            return;
        uint8_t protocol = quote[6];
        Bytes upper{quote + 40, bytes.size - 48};
        if (protocol == 44) {
            if (upper.size < 16 || read16(upper.data + 2) & 0xfff8)
                return;
            protocol = upper.data[0];
            upper = {upper.data + 8, upper.size - 8};
        }
        unsigned mtu = 0, error;
        if (type == 2) {
            const auto advertised = read32(bytes.data + 4);
            if (!advertised)
                return;
            mtu = advertised < minimum_mtu ? minimum_mtu : advertised;
            if (mtu >= path_mtu(destination, now))
                return;
            Path* selected = nullptr;
            for (auto& path : paths_)
                if (path.until && path.destination == destination) {
                    selected = &path;
                    break;
                }
            if (!selected)
                for (auto& path : paths_)
                    if (path.until <= now) {
                        selected = &path;
                        break;
                    }
            if (!selected)
                return;
            *selected = {destination, now + 600 * second, uint16_t(mtu)};
            error = EMSGSIZE;
        } else if (type == 1) {
            error = code == 4   ? ECONNREFUSED
                    : code == 0 ? ENETUNREACH
                    : code == 1 ? EACCES
                                : EHOSTUNREACH;
        } else
            error = type == 3 ? unsigned(ETIMEDOUT) : unsigned(EPROTO);
        output_.path_error(source, destination, protocol, upper, mtu, error);
    }

    void upper(Packet packet, uint64_t now) {
        if (packet.next == 58) {
            timers_changed_ = true;
            if (packet.payload.size < 8 ||
                checksum(packet.source, packet.destination, 58, packet.payload))
                return;
            const auto type = packet.payload.data[0];
            if (type == 130 || type == 131 || type == 132 || type == 143) {
                if (control_owner_)
                    multicast_.receive(packet, now, output_.random());
                return;
            }
            if (type >= 133 && type <= 137) {
                Discovery message;
                if (!discovery(packet, message))
                    return;
                if (control_owner_ && configuration_.duplicate(message)) {
                    output_.changed();
                    return;
                }
                if (type == 134) {
                    if (control_owner_ && !configuration_.advertise(packet.source, message, now))
                        return;
                    if (message.has_mac)
                        neighbors_.learn(packet.source, message.mac, true, now);
                    // Randomize ReachableTime in [0.5, 1.5] BaseReachableTime.
                    const uint64_t base =
                        message.reachable ? uint64_t(message.reachable) * 1000000 : 30 * second;
                    neighbors_.timers(base / 2 + output_.random() % (base + 1),
                                      message.retransmit ? uint64_t(message.retransmit) * 1000000
                                                         : second);
                    if (control_owner_) {
                        output_.advertisement(packet.source, message, now);
                        output_.changed();
                    }
                } else if (type == 135) {
                    if (message.has_mac)
                        neighbors_.learn(packet.source, message.mac, false, now);
                    const auto* local = configuration_.find(message.target);
                    if (!control_owner_ || !local || !local->usable())
                        return;
                    const auto destination =
                        packet.source.unspecified() ? all_nodes : packet.source;
                    const auto hop = destination.multicast() ? destination.ethernet_multicast()
                                     : message.has_mac       ? message.mac
                                                             : incoming_mac_;
                    discovery_output(message.target, destination, 136, message.target,
                                     !packet.source.unspecified(), hop, now);
                } else if (type == 136) {
                    neighbors_.advertise(message, now);
                }
                return;
            }
            if (type == 128 && !packet.payload.data[1] && !packet.destination.multicast() &&
                packet.payload.size <= sizeof(control_)) {
                memcpy(control_, packet.payload.data, packet.payload.size);
                control_[0] = 129;
                write16(control_ + 2, 0);
                write16(control_ + 2, checksum(packet.destination, packet.source, 58,
                                               {control_, packet.payload.size}));
                (void)send(packet.destination, packet.source, 58, {control_, packet.payload.size},
                           now);
            } else if (type < 128)
                transport_error(packet, now);
            else
                output_.icmp(packet, now);
        } else if (packet.next == 17 || packet.next == 6) {
            if (!output_.input(packet, now))
                error(packet, 1, 4, 0, now);
        } else if (packet.next != 59) {
            error(packet, 4, 1, packet.next_pointer, now);
        }
    }

    internet::Mac incoming_mac_;

public:
    explicit Owner(Output& output) : output_(output) {}

    bool needs_timer_scan() const {
        return timers_changed_ || pending_output_;
    }

    Configuration& configuration() {
        return configuration_;
    }

    const Configuration& configuration() const {
        return configuration_;
    }

    /** Exactly one engine controls link configuration; queue peers receive private
     * configuration snapshots and own only neighbors, reassembly and output. */
    void control_owner(bool value) {
        control_owner_ = value;
    }

    bool partition_ids(unsigned lane, unsigned lanes) {
        if (!lanes || lane >= lanes || lanes > 16)
            return false;
        fragment_lane_ = lane;
        fragment_lanes_ = lanes;
        fragment_id_ %= UINT32_MAX / lanes;
        return true;
    }

    void receive_reassembled_error(Bytes bytes, uint64_t now) {
        Packet packet;
        if (decode(bytes, packet) != Decode::okay || packet.next != 58 || packet.payload.size < 8 ||
            packet.payload.data[0] >= 128 ||
            checksum(packet.source, packet.destination, 58, packet.payload))
            return;
        transport_error(packet, now);
    }

    bool initialize(internet::Mac mac, uint64_t now) {
        reset();
        mac_ = mac;
        neighbors_.seed(output_.random());
        fragment_id_ = output_.random() % (UINT32_MAX / fragment_lanes_);
        fragment_wait_ = 0;
        return configuration_.initialize(mac, now, output_.random());
    }

    void reset() {
        timers_changed_ = true;
        pending_output_ = false;
        configuration_ = {};
        neighbors_.clear();
        multicast_ = {};
        reassembly_.clear();
        assembled_.clear();
        for (auto& pending : pending_)
            pending.active = false;
        for (auto& path : paths_)
            path.until = 0;
        for (auto& sent : sent_)
            sent.until = 0;
    }

    void discard_output() {
        pending_output_ = false;
        for (auto& pending : pending_)
            pending.active = false;
    }

    unsigned path_mtu(Address destination, uint64_t now) const {
        unsigned mtu = configuration_.mtu();
        for (const auto& path : paths_)
            if (now < path.until && path.destination == destination && path.mtu < mtu)
                mtu = path.mtu;
        return mtu;
    }

    int send(Address source, Address destination, uint8_t protocol, Bytes payload, uint64_t now) {
        if (!destination.unicast() && !destination.multicast())
            return EINVAL;
        if (payload.size > 8192 || (payload.size && !payload.data))
            return EMSGSIZE;
        if (source.unspecified() && !configuration_.source(destination, source, now))
            return EADDRNOTAVAIL;
        const auto* local = configuration_.find(source);
        if (!local || !local->usable() || now >= local->valid)
            return EADDRNOTAVAIL;
        Address next;
        if (!configuration_.route(destination, next, now))
            return ENETUNREACH;
        const unsigned mtu = path_mtu(destination, now);
        if (payload.size > mtu - 40) {
            if (protocol != 17 && protocol != 58)
                return EMSGSIZE; // TCP adapts MSS; only source datagrams fragment.
            if (now < fragment_wait_)
                return EAGAIN;
            const unsigned chunk = ((mtu - 48) / 8) * 8;
            const unsigned needed = (payload.size + chunk - 1) / chunk;
            unsigned free = 0;
            for (const auto& pending : pending_)
                free += !pending.active;
            if (needed > free)
                return EAGAIN;
            if (!destination.multicast()) {
                const auto* neighbor = neighbors_.resolve(next, now, &timers_changed_);
                if (!neighbor)
                    return ENOBUFS;
                if (neighbor->state == Neighbors::State::failed)
                    return EHOSTUNREACH;
            }
            // Reserve the entire train before any frame enters the NIC. Local
            // backpressure cannot turn an indivisible UDP send into a partial send.
            const auto id = fragment_id_++ * fragment_lanes_ + fragment_lane_;
            if (fragment_id_ == UINT32_MAX / fragment_lanes_) {
                fragment_id_ = 0;
                fragment_wait_ = now + 60 * second;
            }
            size_t offset = 0;
            for (auto& pending : pending_) {
                if (pending.active)
                    continue;
                const size_t length = payload.size - offset < chunk ? payload.size - offset : chunk;
                const bool more = offset + length < payload.size;
                pending_output_ = true;
                pending = {true,
                           source,
                           destination,
                           next,
                           44,
                           uint8_t(destination.multicast() && destination.multicast_scope() <= 2
                                       ? 1
                                       : configuration_.hop_limit()),
                           uint16_t(length + 8),
                           now + 5 * second,
                           {}};
                pending.data[0] = protocol;
                write16(pending.data + 2, uint16_t(offset) | unsigned(more));
                write32(pending.data + 4, id);
                memcpy(pending.data + 8, payload.data + offset, length);
                offset += length;
                if (offset == payload.size)
                    break;
            }
            return 0;
        }
        if (destination.multicast())
            return frame(source, destination, destination.ethernet_multicast(), protocol,
                         destination.multicast_scope() <= 2 ? 1 : configuration_.hop_limit(),
                         payload, now, true)
                       ? 0
                       : EAGAIN;
        auto* neighbor = neighbors_.resolve(next, now, &timers_changed_);
        if (!neighbor)
            return ENOBUFS;
        if (neighbor->usable())
            return frame(source, destination, neighbor->mac, protocol, configuration_.hop_limit(),
                         payload, now, true)
                       ? 0
                       : EAGAIN;
        if (neighbor->state == Neighbors::State::failed)
            return EHOSTUNREACH;
        for (auto& pending : pending_)
            if (!pending.active) {
                pending_output_ = true;
                pending = {true,
                           source,
                           destination,
                           next,
                           protocol,
                           uint8_t(configuration_.hop_limit()),
                           uint16_t(payload.size),
                           now + 5 * second,
                           {}};
                if (payload.size)
                    memcpy(pending.data, payload.data, payload.size);
                return 0;
            }
        return EAGAIN;
    }

    void receive(const internet::Ethernet& ethernet, uint64_t now) {
        if (ethernet.type != 0x86dd || !ethernet.source.unicast() || ethernet.source == mac_)
            return;
        Packet packet;
        Problem problem;
        const auto decoded = decode(ethernet.payload, packet, &problem);
        if (decoded != Decode::okay && decoded != Decode::fragment)
            return;
        if (packet.source.multicast() || packet.source.mapped() || packet.source.loopback() ||
            packet.destination.loopback() || !configuration_.accepts(packet.destination, true))
            return;
        if (packet.destination.multicast()) {
            if (!(ethernet.destination == packet.destination.ethernet_multicast()))
                return;
        } else if (!(ethernet.destination == mac_))
            return;
        // Tentative unicast destinations are accepted only for ND/DAD below.
        if (!packet.destination.multicast()) {
            const auto* local = configuration_.find(packet.destination);
            if (!local || (!local->usable() && (packet.next != 58 || packet.payload.size < 1 ||
                                                packet.payload.data[0] != 136)))
                return;
        }
        incoming_mac_ = ethernet.source;
        if (decoded == Decode::fragment) {
            timers_changed_ = true;
            size_t length;
            if (reassembly_.insert(packet, now, assembled_, length) !=
                Reassembly<8, 8192>::Result::complete)
                return;
            if (decode({assembled_.entries, length}, packet) != Decode::okay)
                return;
            packet.fragmented = true; // Preserve RFC 6980 rejection after reassembly.
            // Error fragments hash independently of the original socket owner.
            // Broadcast the completed private quote once; peers never reassemble
            // or rebroadcast this notification.
            if (packet.next == 58 && packet.payload.size >= 8 && packet.payload.data[0] < 128)
                if constexpr (requires { output_.reassembled_error(packet.original); })
                    output_.reassembled_error(packet.original);
        }
        if (packet.source.unspecified() &&
            (packet.next != 58 || packet.payload.size < 1 ||
             (packet.payload.data[0] != 135 && packet.payload.data[0] != 133)))
            return;
        upper(packet, now);
    }

    void tick(uint64_t now) {
        timers_changed_ = false;
        if (control_owner_) {
            bool changed = false;
            configuration_.tick(
                now,
                [&](Address address) {
                    const auto destination = address.solicited_node();
                    return discovery_output({}, destination, 135, address, false,
                                            destination.ethernet_multicast(), now);
                },
                [&](Address source) {
                    return discovery_output(source, all_routers, 133, {}, false,
                                            all_routers.ethernet_multicast(), now);
                },
                [&] { changed = true; });
            if (changed)
                output_.changed();
        }
        neighbors_.tick(
            now,
            [&](Address address, bool unicast, internet::Mac mac) {
                Address source;
                const auto destination = unicast ? address : address.solicited_node();
                if (configuration_.source(address, source, now))
                    discovery_output(source, destination, 135, address, false,
                                     unicast ? mac : destination.ethernet_multicast(), now);
            },
            [&](Address address) {
                for (auto& pending : pending_)
                    if (pending.active && pending.next == address)
                        pending.active = false;
            });
        if (control_owner_) {
            multicast_.synchronize(configuration_, now, [&] { return output_.random(); });
            Address report_source;
            configuration_.source(all_routers, report_source, now);
            multicast_.tick(report_source, now, [&](Address destination, Bytes bytes) {
                return frame(report_source, destination, destination.ethernet_multicast(), 0, 1,
                             bytes, now, false);
            });
        }
        reassembly_.tick(now, [&](Bytes header, Bytes fragment, Bytes payload) {
            const auto length = header.size + fragment.size + payload.size;
            if (!assembled_.reserve(length))
                return;
            auto* assembled = assembled_.entries;
            memcpy(assembled, header.data, header.size);
            memcpy(assembled + header.size, fragment.data, fragment.size);
            memcpy(assembled + header.size + fragment.size, payload.data, payload.size);
            Packet packet;
            if (decode({assembled_.entries, length}, packet) == Decode::fragment)
                error(packet, 3, 1, 0, now);
        });
        pending_output_ = false;
        for (auto& pending : pending_) {
            if (!pending.active)
                continue;
            const auto* local = configuration_.find(pending.source);
            if (now >= pending.until || !local || !local->usable()) {
                pending.active = false;
                continue;
            }
            const auto* neighbor = neighbors_.find(pending.next);
            const bool multicast = pending.destination.multicast();
            if ((multicast || (neighbor && neighbor->usable())) &&
                frame(pending.source, pending.destination,
                      multicast ? pending.destination.ethernet_multicast() : neighbor->mac,
                      pending.protocol, pending.hop_limit, {pending.data, pending.length}, now,
                      true))
                pending.active = false;
            pending_output_ |= pending.active;
        }
    }

    uint64_t deadline() const {
        auto result = control_owner_ ? configuration_.deadline() : UINT64_MAX;
        auto include = [&](uint64_t at) {
            if (at < result)
                result = at;
        };
        include(neighbors_.deadline());
        include(reassembly_.deadline());
        if (control_owner_)
            include(multicast_.deadline());
        for (const auto& pending : pending_)
            if (pending.active)
                include(pending.until);
        return result;
    }
};
}
