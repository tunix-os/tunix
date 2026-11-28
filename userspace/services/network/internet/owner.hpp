/*-
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Copyright (c) 1982, 1986, 1988, 1993
 *	The Regents of the University of California.  All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 * 3. Neither the name of the University nor the names of its contributors
 *    may be used to endorse or promote products derived from this software
 *    without specific prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE REGENTS AND CONTRIBUTORS ``AS IS'' AND
 * ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
 * ARE DISCLAIMED.  IN NO EVENT SHALL THE REGENTS OR CONTRIBUTORS BE LIABLE
 * FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
 * DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS
 * OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION)
 * HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT
 * LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY
 * OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF
 * SUCH DAMAGE.
 */
// Native ownership adaptation; see third_party/freebsd-net/INTERNET-PORT.md.
#pragma once
#include "wire.hpp"
#include "routes.hpp"
#include <tunix/network_management.h>
#include "neighbor.hpp"
#include "frames.hpp"
#include "../path_mtu_cache.hpp"
#include "../quote_history.hpp"
#include "reassembly.hpp"
#include "identification.hpp"
#include "id_history.hpp"

namespace network::internet {
/** One admitted interface / single-thread owner. No method is reentrant.
 * The caller advances a monotonic nanosecond clock and drains frames; packet
 * input is a private immutable snapshot. Attachment replacement requires a new
 * owner: shutdown invalidates all neighbor, fragment, PMTU and pending state.
 * Runtime bounds are deliberate profile limits, not Internet ABI constants.
 */
class Owner {
public:
    static constexpr size_t max_packet = UINT16_MAX;
    using Routes = RouteSnapshot;
    enum class Send { accepted, full, no_route, too_large, closed };

    struct Stats {
        uint64_t received{}, malformed{}, filtered{}, arp_requests{}, arp_replies{},
            echo_requests{}, echo_replies{}, errors_sent{}, errors_received{}, fragment_complete{},
            dropped{}, output{}, local{}, neighbor_failed{};
    } stats;

    struct Error {
        uint32_t source{}, destination{};
        uint16_t identification{}, mtu{};
        uint8_t protocol{}, type{}, code{};
        uint8_t transport[8]{};
    };

private:
    struct Pending;
    using NeighborCache = Neighbors<Pending>;
    using Neighbor = NeighborCache::Entry;

    struct Pending {
        Neighbor* neighbor{};
        Pending *previous{}, *next{}, *older{}, *newer{};
        uint64_t expires{};
        size_t size{}, fragment_offset{};
        uint16_t fragment_mtu{};

        uint8_t* bytes() { return reinterpret_cast<uint8_t*>(this + 1); }
        size_t charge() const { return sizeof(Pending) + size; }
    };

    const NeighborSettings& neighbor_settings_;
    Neighbor local_{};
    Neighbor *ready_head_{}, *ready_tail_{};
    Pending *expiration_head_{}, *expiration_tail_{};
    size_t pending_count_{};
    bool ready_retry_{}, inline_busy_{};
    alignas(Pending) uint8_t inline_packet_[sizeof(Pending) + 1500];

    using Quoted = QuoteKey<uint32_t>;
    QuoteHistory<Quoted, 30000000000ull> recent_;

    PathMtuCache<uint32_t, 2048, 1> paths_;

    Error errors_[16]{};
    unsigned error_head_{}, error_count_{};
    InterfaceAddress interface_{};
    Mac mac_{};
    Routes routes_{};
    NeighborCache neighbors_;
    void* reassembled_context_{};
    void (*reassembled_error_)(void*, Bytes){};
    Reassembly fragments_;
    Frames frames_;
    uint64_t now_{}, refill_{};
    unsigned tokens_ = 32;
    uint16_t id_{};
    DatagramIds fragment_ids_{};
    IdHistory* history_{}; // Borrowed from the enclosing worker, survives reconfiguration.
    bool active_ = true;
    void* udp_context_{};
    void* tcp_context_{};
    void (*tcp_input_)(void*, const IPv4&){};
    bool (*udp_input_)(void*, const IPv4&){};
    configuration::Buffer<uint8_t> assembly_, echo_reply_;

    void unready(Neighbor& n) {
        if (!n.ready)
            return;
        (n.ready_previous ? n.ready_previous->ready_next : ready_head_) = n.ready_next;
        (n.ready_next ? n.ready_next->ready_previous : ready_tail_) = n.ready_previous;
        n.ready_previous = n.ready_next = nullptr;
        n.ready = false;
    }

    void ready(Neighbor& n) {
        if (n.ready || !n.head || (n.address && n.state == NeighborCache::State::incomplete))
            return;
        n.ready_previous = ready_tail_;
        (ready_tail_ ? ready_tail_->ready_next : ready_head_) = &n;
        ready_tail_ = &n;
        n.ready = ready_retry_ = true;
    }

    Pending* allocate_pending(size_t bytes) {
        void* storage;
        if (!inline_busy_ && bytes <= sizeof(inline_packet_) - sizeof(Pending)) {
            inline_busy_ = true;
            storage = inline_packet_;
        } else {
            storage = malloc(sizeof(Pending) + bytes);
            if (!storage)
                return nullptr;
        }
        auto* packet = new (storage) Pending{};
        packet->size = bytes;
        return packet;
    }

    void free_pending(Pending* packet) {
        if (static_cast<void*>(packet) == inline_packet_)
            inline_busy_ = false;
        else
            free(packet);
    }

    void enqueue(Pending& packet, Neighbor& n) {
        packet.neighbor = &n;
        packet.previous = n.tail;
        (n.tail ? n.tail->next : n.head) = &packet;
        n.tail = &packet;

        // Most deadlines append. A queued submission from another owner can
        // have an older timestamp and is inserted at its actual deadline.
        auto* older = expiration_tail_;
        while (older && older->expires > packet.expires)
            older = older->older;
        auto* newer = older ? older->newer : expiration_head_;
        (older ? older->newer : expiration_head_) = &packet;
        (newer ? newer->older : expiration_tail_) = &packet;
        packet.older = older;
        packet.newer = newer;

        n.queued_bytes += packet.charge();
        ++pending_count_;
        ready(n);
    }

    void retire(Pending& packet, bool dropped) {
        auto& n = *packet.neighbor;
        (packet.previous ? packet.previous->next : n.head) = packet.next;
        (packet.next ? packet.next->previous : n.tail) = packet.previous;
        (packet.older ? packet.older->newer : expiration_head_) = packet.newer;
        (packet.newer ? packet.newer->older : expiration_tail_) = packet.older;
        n.queued_bytes -= packet.charge();
        if (!n.head) {
            unready(n);
            if (n.address)
                neighbors_.drained(n);
        }
        --pending_count_;
        stats.dropped += dropped;
        free_pending(&packet);
    }

    void clear_pending() {
        while (expiration_head_)
            retire(*expiration_head_, false);
        ready_retry_ = false;
    }

    void learn_neighbor(uint32_t address, Mac mac, bool request_to_us) {
        if (auto* n = neighbors_.learn(address, mac, now_, request_to_us))
            ready(*n);
    }

    bool owns(uint32_t address) const {
        return routes_.owns(interface_.attachment, address);
    }

    bool on_link(uint32_t address) const {
        return routes_.reachable(interface_.attachment, address);
    }

    bool valid_source(uint32_t address) const {
        return routes_.valid_peer(interface_.attachment, address);
    }

    bool token() {
        if (!tokens_)
            return false;
        --tokens_;
        return true;
    }

    static bool broadcast(Mac mac) {
        for (auto byte : mac.bytes)
            if (byte != 255)
                return false;
        return true;
    }

    bool arp_frame(uint32_t target, const Mac* destination, uint32_t sender = 0) {
        // Replies identify the address actually queried. Requests choose an
        // on-link sender even when the interface primary is on another subnet.
        const auto* selected = routes_.source(interface_.attachment, target, sender);
        if (!selected) return false;
        auto* frame = frames_.push();
        if (!frame) {
            ++stats.dropped;
            return false;
        }
        frame->size = 60;
        memset(frame->bytes, 0, 60);
        auto* p = frame->bytes;
        if (destination)
            memcpy(p, destination->bytes, 6);
        else
            memset(p, 255, 6);
        memcpy(p + 6, mac_.bytes, 6);
        write16(p + 12, 0x0806);
        p += 14;
        write16(p, 1);
        write16(p + 2, 0x0800);
        p[4] = 6;
        p[5] = 4;
        write16(p + 6, destination ? 2 : 1);
        memcpy(p + 8, mac_.bytes, 6);
        write32(p + 14, selected->address);
        if (destination)
            memcpy(p + 18, destination->bytes, 6);
        write32(p + 24, target);
        if (destination)
            ++stats.arp_replies;
        else
            ++stats.arp_requests;
        return true;
    }

    uint16_t path_mtu(uint32_t destination, uint32_t next) const {
        return paths_.limit(destination, next, interface_.mtu, now_);
    }

    void record(const IPv4& ip, uint32_t next) {
        if (ip.payload.size < 8)
            return;
        recent_.remember({ip.source, ip.destination, next, Quoted::prefix(ip.payload.data),
                          ip.identification, uint16_t(ip.header.size + ip.payload.size),
                          ip.protocol}, now_);
    }

    void publish_error(const IPv4& quote, uint8_t type, uint8_t code, uint16_t mtu) {
        if (error_count_ == 16) {
            ++stats.dropped;
            return;
        }
        auto& error = errors_[(error_head_ + error_count_++) % 16];
        error = {quote.source,
                 quote.destination,
                 quote.identification,
                 mtu,
                 quote.protocol,
                 type,
                 code,
                 {}};
        memcpy(error.transport, quote.payload.data, 8);
    }

    enum class Transmission { blocked, fragment, done };

    // Publish one frame per visit. A queued fragment commits its offset. The
    // pending record remains the owner of the rest through queue backpressure.
    Transmission transmit(Pending& pending, Mac destination) {
        IPv4 ip;
        if (ipv4({pending.bytes(), pending.size}, ip) != Decode::okay)
            return Transmission::done;
        const auto mtu = pending.fragment_mtu ? pending.fragment_mtu : path_mtu(ip.destination, pending.neighbor->address);
        if (ip.dont_fragment && pending.size > mtu) {
            if (ip.payload.size >= 8)
                publish_error(ip, 3, 4, uint16_t(mtu));
            ++stats.dropped;
            return Transmission::done;
        }
        // An unfragmented datagram already has its final, validated IP header
        // and checksum. Only the Ethernet header and minimum-frame padding
        // belong to this layer on the normal TCP path.
        if (pending.size <= mtu) {
            auto* frame = frames_.push();
            if (!frame) return Transmission::blocked;
            memcpy(frame->bytes, destination.bytes, 6);
            memcpy(frame->bytes + 6, mac_.bytes, 6);
            write16(frame->bytes + 12, 0x0800);
            memcpy(frame->bytes + 14, pending.bytes(), pending.size);
            frame->size = 14 + pending.size;
            if (frame->size < 60) {
                memset(frame->bytes + frame->size, 0, 60 - frame->size);
                frame->size = 60;
            }
            record(ip, pending.neighbor->address);
            ++stats.output;
            return Transmission::done;
        }
        // Copy-only options on later fragments. Pad to a four-byte boundary.
        uint8_t copied[40]{};
        unsigned copy_size = 0;
        for (size_t i = 0; i < ip.options.size;) {
            const auto kind = ip.options.data[i];
            if (!kind)
                break;
            if (kind == 1) {
                ++i;
                continue;
            }
            const auto length = ip.options.data[i + 1];
            if (kind & 128) {
                memcpy(copied + copy_size, ip.options.data + i, length);
                copy_size += length;
            }
            i += length;
        }
        copy_size = (copy_size + 3) & ~3u;
        const size_t offset = pending.fragment_offset;
        const size_t header = offset ? 20 + copy_size : ip.header.size;
        if (mtu < header + 8) {
            ++stats.dropped;
            return Transmission::done;
        }
        size_t length = ip.payload.size - offset;
        if (length > mtu - header)
            length = (mtu - header) & ~size_t(7);
        auto* frame = frames_.push();
        if (!frame)
            return Transmission::blocked;
        frame->size = 14 + header + length;
        if (frame->size < 60)
            frame->size = 60;
        memset(frame->bytes, 0, frame->size);
        memcpy(frame->bytes, destination.bytes, 6);
        memcpy(frame->bytes + 6, mac_.bytes, 6);
        write16(frame->bytes + 12, 0x0800);
        auto* p = frame->bytes + 14;
        memcpy(p, ip.header.data, offset ? 20 : header);
        if (offset && copy_size)
            memcpy(p + 20, copied, copy_size);
        p[0] = uint8_t(0x40 | (header / 4));
        write16(p + 2, uint16_t(header + length));
        write16(p + 6,
                uint16_t(offset / 8) | (offset + length < ip.payload.size ? 0x2000 : 0));
        write16(p + 10, 0);
        write16(p + 10, checksum({p, header}));
        memcpy(p + header, ip.payload.data + offset, length);
        if (!offset) {
            IPv4 first;
            if (ipv4({p, header + length}, first) == Decode::okay)
                record(first, pending.neighbor->address);
        }
        pending.fragment_offset += length;
        pending.fragment_mtu = mtu;
        ++stats.output;
        return pending.fragment_offset == ip.payload.size ? Transmission::done
                                                          : Transmission::fragment;
    }

    bool icmp_error_allowed(const IPv4& ip) const {
        if (ip.fragment_offset || ip.payload.size < 8 || !valid_source(ip.source))
            return false;
        if (ip.protocol != 1)
            return true;
        if (!ip.payload.size)
            return false;
        const auto type = ip.payload.data[0];
        // FreeBSD icmp_error suppression: never answer an ICMP error with another.
        return type == 0 || type == 8 || type == 13 || type == 14 || type == 15 || type == 16 ||
               type == 17 || type == 18;
    }

    void error(const IPv4& ip, uint8_t type, uint8_t code, uint8_t pointer = 0) {
        if (!icmp_error_allowed(ip) || !token())
            return;
        uint8_t message[8 + 60 + 8]{};
        message[0] = type;
        message[1] = code;
        message[4] = pointer;
        const auto payload = ip.payload.size < 8 ? ip.payload.size : 8;
        memcpy(message + 8, ip.header.data, ip.header.size);
        memcpy(message + 8 + ip.header.size, ip.payload.data, payload);
        const auto size = 8 + ip.header.size + payload;
        write16(message + 2, checksum({message, size}));
        if (send(ip.source, 1, {message, size}, false, {}, ip.destination) == Send::accepted)
            ++stats.errors_sent;
    }

    void received_error(const IPv4& ip) {
        const auto* p = ip.payload.data;
        const auto type = p[0], code = p[1];
        if ((type != 3 && type != 11 && type != 12) || (type == 3 && code > 15) ||
            (type == 11 && code > 1) || (type == 12 && code > 2) || ip.payload.size < 8 + 20 + 8)
            return;
        const auto* q = p + 8;
        const size_t header = (q[0] & 15) * 4;
        if ((q[0] >> 4) != 4 || header < 20 || header > 60 || ip.payload.size < 8 + header + 8 ||
            read16(q + 2) < header + 8 || checksum({q, header}) || (read16(q + 6) & 0x9fff))
            return;
        const auto source = read32(q + 12), destination = read32(q + 16);
        SelectedRoute route;
        if (ip.destination != source ||
            !routes_.select(interface_.attachment.domain, destination, source, route) ||
            route.attachment != interface_.attachment)
            return;
        const Quoted key{source, destination, route.next_hop, Quoted::prefix(q + header),
                         read16(q + 4), read16(q + 2), q[9]};
        if (!recent_.contains(key, now_))
            return;
        uint16_t mtu = 0;
        if (type == 3 && code == 4) {
            if (!(read16(q + 6) & 0x4000))
                return;
            mtu = read16(p + 6);
            if (!mtu) {
                const uint16_t plateaus[]{65535, 32000, 17914, 8166, 4352, 2002,
                                          1492, 1006, 508, 296, 68};
                for (auto value : plateaus)
                    if (value < key.length) {
                        mtu = value;
                        break;
                    }
            }
            if (mtu < 68 || mtu >= key.length ||
                !paths_.reduce(destination, route.next_hop, mtu, interface_.mtu, now_))
                return;
        }
        IPv4 quote;
        quote.source = source;
        quote.destination = destination;
        quote.identification = key.id;
        quote.protocol = key.protocol;
        quote.payload = {q + header, 8};
        publish_error(quote, type, code, mtu);
        recent_.consume(key);
        ++stats.errors_received;
    }

    bool options(const IPv4& ip) {
        for (size_t i = 0; i < ip.options.size;) {
            const auto* p = ip.options.data + i;
            const auto kind = p[0];
            if (!kind)
                break;
            if (kind == 1) {
                ++i;
                continue;
            }
            const auto size = p[1];
            bool bad = false;
            if (kind == 7 || kind == 131 || kind == 137)
                bad = size < 3 || (size - 3) % 4 || p[2] < 4 || (p[2] - 4) % 4;
            if (kind == 68) {
                const auto flag = size >= 4 ? p[3] & 15 : 255;
                const auto stride = flag ? 8 : 4;
                bad = size < 4 || (flag != 0 && flag != 1 && flag != 3) || p[2] < 5 ||
                      (p[2] - 5) % stride || (size - 4) % stride;
            }
            if (bad) {
                error(ip, 12, 0, uint8_t(20 + i + 2));
                return false;
            }
            if (kind == 131 || kind == 137) {
                error(ip, 3, 5);
                return false;
            }
            i += size;
        }
        return true;
    }

    void deliver(const IPv4& ip, bool local) {
        if (!options(ip)) {
            ++stats.malformed;
            return;
        }
        if (ip.protocol == 6 && tcp_input_) {
            tcp_input_(tcp_context_, ip);
            return;
        }
        if (ip.protocol == 17 && udp_input_) {
            if (!udp_input_(udp_context_, ip)) {
                if (local && ip.payload.size >= 8)
                    publish_error(ip, 3, 3, 0);
                else
                    error(ip, 3, 3);
            }
            return;
        }
        if (ip.protocol != 1) {
            error(ip, 3, 2);
            return;
        }
        if (ip.payload.size < 8 || checksum(ip.payload)) {
            ++stats.malformed;
            return;
        }
        const auto type = ip.payload.data[0], code = ip.payload.data[1];
        if (type == 0 && !code) {
            ++stats.echo_replies;
            return;
        }
        if (type != 8 || code) {
            if (!local)
                received_error(ip);
            return;
        }
        ++stats.echo_requests;
        if (!token() || !echo_reply_.reserve(ip.payload.size)) {
            ++stats.dropped;
            return;
        }
        auto* message = echo_reply_.entries;
        memcpy(message, ip.payload.data, ip.payload.size);
        message[0] = 0;
        write16(message + 2, 0);
        write16(message + 2, checksum({message, ip.payload.size}));
        uint8_t opts[40]{};
        memcpy(opts, ip.options.data, ip.options.size);
        for (size_t i = 0; i < ip.options.size;) {
            auto* p = opts + i;
            if (!p[0])
                break;
            if (p[0] == 1) {
                ++i;
                continue;
            }
            const auto length = p[1];
            if (p[0] == 7 && unsigned(p[2]) + 3 <= length) {
                write32(p + p[2] - 1, ip.destination);
                p[2] += 4;
            } else if (p[0] == 68) {
                const unsigned flag = p[3] & 15, stride = flag ? 8 : 4;
                const unsigned position = p[2] - 1;
                if (position + stride <= length) {
                    if (flag != 3 || read32(p + position) == ip.destination) {
                        if (flag == 1)
                            write32(p + position, ip.destination);
                        // Monotonic time is not UTC: RFC 791's high bit says so.
                        write32(p + position + (flag ? 4 : 0),
                                0x80000000u | uint32_t(now_ / 1000000 % 86400000));
                        p[2] += stride;
                    }
                } else if ((p[3] >> 4) == 15) {
                    error(ip, 12, 0, uint8_t(20 + i + 3));
                    return;
                } else
                    p[3] += 16;
            }
            i += length;
        }
        (void)send(ip.source, 1, {message, ip.payload.size}, false, {opts, ip.options.size},
                   ip.destination);
    }

public:
    Owner(InterfaceAddress interface, Mac mac, const Routes& routes, FragmentBudget& fragments,
          ByteBudget& quotes, const NeighborSettings& neighbors = default_neighbors,
          const size_t& tx_queue_len = Frames::default_limit)
        : neighbor_settings_(neighbors), recent_(quotes), interface_(interface), mac_(mac),
          routes_(routes),
          neighbors_(neighbors), fragments_(fragments), frames_(tx_queue_len) {
        if (!interface.attachment.valid() || !mac.unicast() || interface.mtu < 68 ||
            interface.mtu > 1500 || !routes_.owns(interface.attachment, interface.address))
            active_ = false;
    }

    void seed_ipv4_indexes(uint64_t seed) {
        fragments_.seed(seed);
        neighbors_.seed(neighbor_hash_mix(seed));
        paths_.seed(neighbor_hash_mix(seed + 1));
        recent_.seed(neighbor_hash_mix(seed + 2));
    }

    void id_history(IdHistory& history) { history_ = &history; }

    /** Owner-thread hook. false means a validated datagram had no bound port;
     * malformed/congested packets are consumed without generating ICMP. */
    void tcp_input(void* context, void (*input)(void*, const IPv4&)) {
        tcp_context_ = context;
        tcp_input_ = input;
    }

    void udp_input(void* context, bool (*input)(void*, const IPv4&)) {
        udp_context_ = context;
        udp_input_ = input;
    }

    ~Owner() { clear_pending(); }

    Owner(const Owner&) = delete;
    Owner& operator=(const Owner&) = delete;

    const Frames::Frame* output() const {
        return frames_.front();
    }

    /** Transport calls only after all TX CQEs return. A clock timeout or driver
     * loss is not a completion fence and must never permit ID reuse. */
    void transmit_quiescent(uint64_t now) {
        if (!history_ && active_ && !frames_.front() && !pending_count())
            fragment_ids_.quiescent(now);
    }

    void output_done() {
        frames_.pop();
        if (ready_head_)
            ready_retry_ = true;
    }

    size_t fragment_count() const {
        return fragments_.live();
    }

    size_t pending_count() const { return pending_count_; }

    uint16_t mtu(uint32_t destination, uint32_t source = 0) const {
        SelectedRoute route;
        if (routes_.select(interface_.attachment.domain, destination, source, route) &&
            route.attachment == interface_.attachment)
            return path_mtu(destination, route.next_hop);
        return interface_.mtu;
    }

    bool take_error(Error& error) {
        if (!error_count_)
            return false;
        error = errors_[error_head_];
        error_head_ = (error_head_ + 1) % 16;
        --error_count_;
        return true;
    }

    /** Owner boundary only, after every producer has stopped and TX leases have
     * retired. Socket queues live above this layer and remain intact. */
    void reconfigure(InterfaceAddress interface, const Routes& routes) {
        shutdown();
        interface_ = interface;
        routes_ = routes;
        active_ = interface.address && routes_.owns(interface.attachment, interface.address);
    }

    void flush_neighbors() {
        neighbors_.flush(now_, [&](Neighbor& n) { unready(n); });
    }

    template <class Visit> void neighbors(Visit visit) const { neighbors_.visit(visit); }

    // Freeze/discard unsent Internet work, without claiming device retirement.
    void discard_output() {
        frames_.clear();
        clear_pending();
    }

    void shutdown() {
        active_ = false;
        frames_.clear();
        clear_pending();
        neighbors_.clear();
        fragments_.clear();
        assembly_.clear();
        echo_reply_.clear();
        recent_.clear();
        paths_.clear();
        error_count_ = 0;
    }

    /** Complete a TCP segmentation template in an unpublished TX lease.
     * Ordinary routing and ARP handle misses. Preserve the same ICMP quote
     * history as software segmentation, including each segment's sequence. */
    bool tcp_train(uint32_t source, uint32_t destination, uint8_t* frame,
                   unsigned tcp_bytes, unsigned header, unsigned mss) {
        SelectedRoute route;
        if (!active_ || !owns(source) || owns(destination) || destination >> 24 == 127 ||
            pending_count() || output() || !mss ||
            !routes_.select(interface_.attachment.domain, destination, source, route) ||
            !(route.attachment == interface_.attachment) ||
            header + 20 + mss > path_mtu(destination, route.next_hop))
            return false;
        const auto* neighbor = neighbors_.find(route.next_hop);
        if (!neighbor || neighbor->state != NeighborCache::State::reachable) return false;
        memcpy(frame, neighbor->mac.bytes, 6);
        memcpy(frame + 6, mac_.bytes, 6);
        write16(frame + 12, 0x0800);
        auto* ip = frame + 14;
        memset(ip, 0, 20);
        ip[0] = 0x45;
        write16(ip + 2, 20 + tcp_bytes);
        write16(ip + 4, uint16_t(id_ + 1));
        write16(ip + 6, 0x4000);
        ip[8] = 64;
        ip[9] = 6;
        write32(ip + 12, source);
        write32(ip + 16, destination);
        const auto sequence = read32(frame + 38);
        for (unsigned offset = 0; offset < tcp_bytes - header; offset += mss) {
            auto length = tcp_bytes - header - offset;
            if (length > mss) length = mss;
            uint8_t prefix[8];
            memcpy(prefix, frame + 34, 4);
            write32(prefix + 4, sequence + offset);
            recent_.remember({source, destination, route.next_hop, Quoted::prefix(prefix), ++id_,
                              uint16_t(20 + header + length), 6}, now_);
            ++stats.output;
        }
        return true;
    }

    /** Queue an owned datagram. accepted means retained, not transmitted. The
     * physical route must belong to this owner; a coordinator selects the owner.
     * Local addresses/127/8 use the same bounded queue, without ARP or NIC access.
     * bound_source selects any admitted address on this link, including for
     * remote sends; zero uses deterministic routing source selection. */
    Send send(uint32_t destination, uint8_t protocol, Bytes payload, bool df = false,
              Bytes opts = {}, uint32_t bound_source = 0, uint64_t submitted_at = 0) {
        if (!active_)
            return Send::closed;
        if ((payload.size && !payload.data) || opts.size > 40 || opts.size % 4 ||
            (opts.size && !opts.data) || payload.size > max_packet - 20 - opts.size)
            return Send::too_large;
        const bool loopback = (destination >> 24) == 127;
        const bool local = owns(destination) || loopback;
        if (bound_source && (loopback ? (bound_source >> 24) != 127 : !owns(bound_source)))
            return Send::no_route;
        SelectedRoute route;
        if (!local && (!routes_.select(interface_.attachment.domain, destination,
                                       bound_source, route) ||
                       !(route.attachment == interface_.attachment)))
            return Send::no_route;
        if (!local && df && 20 + opts.size + payload.size > path_mtu(destination, route.next_hop))
            return Send::too_large;
        auto* neighbor = local ? &local_ : neighbors_.touch(route.next_hop, now_);
        const auto queued = neighbor ? neighbor->queued_bytes : 0;
        const size_t datagram_size = 20 + opts.size + payload.size;
        const size_t charge = sizeof(Pending) + datagram_size;
        if (queued > neighbor_settings_.queue_bytes ||
            charge > neighbor_settings_.queue_bytes - queued)
            return Send::full;
        const uint32_t source = local ? (bound_source ? bound_source : (loopback ? 0x7f000001 : destination))
                                      : route.source;
        uint16_t identification = 0;
        if (df || local)
            identification = ++id_;
        else if (history_) {
            auto* ids = history_->find(interface_.attachment.domain, source);
            if (!ids || !history_->acquire(*ids, now_, identification)) return Send::full;
        } else if (!fragment_ids_.acquire(now_, identification)) return Send::full;
        auto* packet = allocate_pending(datagram_size);
        if (!packet)
            return Send::full;
        auto* bytes = packet->bytes();
        memset(bytes, 0, 20);
        bytes[0] = uint8_t(0x45 + opts.size / 4);
        write16(bytes + 2, uint16_t(packet->size));
        write16(bytes + 4, identification);
        write16(bytes + 6, df ? 0x4000 : 0);
        bytes[8] = 64;
        bytes[9] = protocol;
        write32(bytes + 12, source);
        write32(bytes + 16, destination);
        if (opts.size)
            memcpy(bytes + 20, opts.data, opts.size);
        if (payload.size)
            memcpy(bytes + 20 + opts.size, payload.data, payload.size);
        write16(bytes + 10, checksum({bytes, 20 + opts.size}));
        IPv4 check;
        if (ipv4({bytes, packet->size}, check) != Decode::okay) {
            free_pending(packet);
            return Send::too_large;
        }
        if (!neighbor)
            neighbor = neighbors_.insert(route.next_hop, now_);
        if (!neighbor) {
            free_pending(packet);
            return Send::full;
        }
        const auto admitted = submitted_at > now_ ? submitted_at : now_;
        constexpr uint64_t lifetime = 4000000000ull;
        packet->expires = admitted <= UINT64_MAX - lifetime ? admitted + lifetime : UINT64_MAX;
        enqueue(*packet, *neighbor);
        return Send::accepted;
    }

    /** Owner-thread hook for a fully validated reassembled ICMP error. Other
     * owners of this same immutable attachment may check their private recent-
     * output records. The hook must copy before returning; assembly is borrowed. */
    void reassembled_errors(void* context, void (*input)(void*, Bytes)) {
        reassembled_context_ = context; reassembled_error_ = input;
    }

    // Trusted attachment-scoped delivery, after another owner admitted L2 and
    // completed reassembly. Recheck L3 and only admit complete ICMP errors;
    // ordinary external ingress must still enter through receive().
    void receive_reassembled_error(Bytes bytes) {
        IPv4 ip;
        if (!active_ || ipv4(bytes, ip) != Decode::okay || ip.more_fragments || ip.fragment_offset ||
            !owns(ip.destination) || !valid_source(ip.source) || ip.protocol != 1 ||
            ip.payload.size < 8 || (ip.payload.data[0] != 3 && ip.payload.data[0] != 11 && ip.payload.data[0] != 12))
            return;
        deliver(ip, false);
    }

    bool partition_ids(unsigned index, unsigned count) {
        return fragment_ids_.partition(index, count);
    }

    // Passive copies of ARP update owner-local caches but do not duplicate the
    // interface's reply. All Ethernet/ARP admission checks below still apply.
    void receive(Bytes bytes, bool passive_arp = false) {
        if (!active_)
            return;
        ++stats.received;
        Ethernet frame;
        if (ethernet(bytes, frame) != Decode::okay) {
            ++stats.malformed;
            return;
        }
        if (!(frame.destination == mac_) && !broadcast(frame.destination)) {
            ++stats.filtered;
            return;
        }
        if (!frame.source.unicast() || frame.source == mac_) {
            ++stats.filtered;
            return;
        }
        if (frame.type == 0x0806) {
            Arp request;
            if (arp(frame, request) != Decode::okay) {
                ++stats.malformed;
                return;
            }
            if (!owns(request.target_ip) ||
                owns(request.sender_ip) ||
                (request.sender_ip && (!valid_source(request.sender_ip) || !on_link(request.sender_ip)))) {
                ++stats.filtered;
                return;
            }
            if (request.operation == 1) {
                if (request.sender_ip)
                    learn_neighbor(request.sender_ip, request.sender, true);
                if (!passive_arp && token())
                    arp_frame(request.sender_ip, &request.sender, request.target_ip);
            } else if (frame.destination == mac_ && request.target == mac_ && request.sender_ip)
                learn_neighbor(request.sender_ip, request.sender, false);
            return;
        }
        // Never generate ICMP or deliver unicast IP from an L2 group packet.
        if (!(frame.destination == mac_)) {
            ++stats.filtered;
            return;
        }
        IPv4 ip;
        const auto decoded = ipv4(frame.payload, ip);
        if (decoded != Decode::okay) {
            ++stats.malformed;
            return;
        }
        if (!owns(ip.destination) || !valid_source(ip.source)) {
            ++stats.filtered;
            return;
        }
        if (ip.more_fragments || ip.fragment_offset) {
            size_t size = 0;
            const auto result = fragments_.insert(interface_.attachment, ip, now_, assembly_, size);
            if (result == Reassembly::Result::complete) {
                ++stats.fragment_complete;
                IPv4 reassembled;
                if (ipv4({assembly_.entries, size}, reassembled) == Decode::okay) {
                    deliver(reassembled, false);
                    if (reassembled_error_ && reassembled.protocol == 1 && reassembled.payload.size >= 8 &&
                        (reassembled.payload.data[0] == 3 || reassembled.payload.data[0] == 11 ||
                         reassembled.payload.data[0] == 12))
                        reassembled_error_(reassembled_context_, {assembly_.entries, size});
                }
            } else if (result != Reassembly::Result::pending)
                ++stats.dropped;
        } else
            deliver(ip, false);
    }

    uint64_t next_deadline() {
        uint64_t result = neighbors_.next_deadline();
        if (fragments_.next_deadline() < result) result = fragments_.next_deadline();
        if (paths_.deadline() < result) result = paths_.deadline();
        if (recent_.deadline() < result) result = recent_.deadline();
        if (expiration_head_ && expiration_head_->expires < result)
            result = expiration_head_->expires;
        if (ready_head_ && ready_retry_)
            return 0;
        return result;
    }

    void tick(uint64_t now) {
        if (!active_ || now < now_)
            return;
        now_ = now;
        if (now - refill_ >= 1000000000) {
            tokens_ = 32;
            refill_ = now;
        }
        paths_.tick(now);
        recent_.tick(now);
        fragments_.tick(now, assembly_, [&](Attachment, Bytes header, Bytes payload) {
            IPv4 ip;
            ip.source = read32(header.data + 12);
            ip.destination = read32(header.data + 16);
            ip.protocol = header.data[9];
            ip.header = header;
            ip.payload = payload;
            error(ip, 11, 1);
        });
        constexpr unsigned packet_batch = 32;
        for (unsigned i = 0; i < packet_batch && expiration_head_ &&
                             now >= expiration_head_->expires; ++i)
            retire(*expiration_head_, true);
        neighbors_.tick(
            now,
            [&](uint32_t address) { return arp_frame(address, nullptr); },
            [&](Neighbor& n) {
                ++stats.neighbor_failed;
                ready(n);
            },
            [&](Neighbor& n) { unready(n); });

        // Round robin by next hop. Frame backpressure on one peer leaves
        // enough opportunity to drain local delivery or failed peers.
        Neighbor* blocked = nullptr;
        bool progressed = false;
        for (unsigned i = 0; i < packet_batch && ready_head_; ++i) {
            auto* next = local_.ready && i % 4 == 0 ? &local_ : ready_head_;
            if (next == blocked)
                break;
            auto& n = *next;
            auto& packet = *n.head;
            unready(n);
            if (now >= packet.expires || (n.address && n.state == NeighborCache::State::failed)) {
                retire(packet, true);
                progressed = true;
            } else if (!n.address) {
                IPv4 ip;
                if (ipv4({packet.bytes(), packet.size}, ip) == Decode::okay) {
                    ++stats.local;
                    deliver(ip, true);
                }
                retire(packet, false);
                progressed = true;
            } else {
                const auto result = transmit(packet, n.mac);
                if (result == Transmission::done)
                    retire(packet, false);
                if (result != Transmission::blocked)
                    progressed = true;
                else if (!blocked)
                    blocked = &n;
            }
            ready(n);
        }
        ready_retry_ = ready_head_ && progressed;
    }
};
}
