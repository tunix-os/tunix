// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include "wire.hpp"
#include <new>
#include <stdlib.h>

namespace network::ipv6 {
struct EgressDatagram;

/** Each next hop owns its unresolved FIFO and one position in the ready list. */
struct EgressPeer {
    EgressDatagram *head{}, *tail{};
    EgressPeer *previous{}, *next{};
    size_t bytes{};
    bool listed{};
};

/** One owned payload, with a cursor that advances only after NIC submission. */
struct EgressDatagram {
    EgressPeer* peer;
    EgressDatagram *previous{}, *next{}, *older{}, *newer{};
    Address source, destination, next_hop;
    uint64_t expires;
    unsigned length, offset{}, chunk{};
    uint32_t fragment_id{};
    uint8_t protocol, hop_limit;

    uint8_t* data() {
        return reinterpret_cast<uint8_t*>(this + 1);
    }

    size_t charge() const {
        return sizeof(*this) + length;
    }
};

/** The Ethernet TX limit funds one owner/queue. Unresolved neighbors also
 * have the Linux NDISC byte limit. Neither value preallocates backing. */
struct EgressSettings {
    size_t queue_bytes = 1000 * 1514;
    size_t unresolved_bytes = 212992;
};

inline constexpr EgressSettings default_egress_settings;

/** Intrusive indices permit constant-time retirement by age and ready-peer
 * rotation. An unresolved neighbor stays off the ready list until NDISC
 * accepts a link-layer address or reports failure. */
class Egress {
    EgressDatagram *oldest_{}, *newest_{};
    EgressPeer *head_{}, *tail_{};
    size_t bytes_{};

    void unlist(EgressPeer& peer) {
        if (!peer.listed)
            return;
        (peer.previous ? peer.previous->next : head_) = peer.next;
        (peer.next ? peer.next->previous : tail_) = peer.previous;
        peer.previous = peer.next = nullptr;
        peer.listed = false;
    }

public:
    Egress() = default;
    Egress(const Egress&) = delete;
    Egress& operator=(const Egress&) = delete;

    ~Egress() {
        clear();
    }

    void ready(EgressPeer& peer) {
        if (!peer.head || peer.listed)
            return;
        peer.previous = tail_;
        (tail_ ? tail_->next : head_) = &peer;
        tail_ = &peer;
        peer.listed = true;
    }

    void rotate(EgressPeer& peer) {
        if (&peer != tail_) {
            unlist(peer);
            ready(peer);
        }
    }

    EgressDatagram* front() const {
        return head_ ? head_->head : nullptr;
    }

    uint64_t deadline() const {
        return oldest_ ? oldest_->expires : UINT64_MAX;
    }

    void retire(EgressDatagram& packet) {
        auto& peer = *packet.peer;
        (packet.previous ? packet.previous->next : peer.head) = packet.next;
        (packet.next ? packet.next->previous : peer.tail) = packet.previous;
        (packet.older ? packet.older->newer : oldest_) = packet.newer;
        (packet.newer ? packet.newer->older : newest_) = packet.older;
        if (!peer.head)
            unlist(peer);
        peer.bytes -= packet.charge();
        bytes_ -= packet.charge();
        free(&packet);
    }

    EgressDatagram* append(EgressPeer& peer, Address source, Address destination, Address next_hop,
                           uint8_t protocol, uint8_t hop_limit, Bytes payload, uint64_t expires,
                           bool resolved, const EgressSettings& settings) {
        const size_t charge = sizeof(EgressDatagram) + payload.size;
        if (charge > settings.queue_bytes || (!resolved && charge > settings.unresolved_bytes))
            return nullptr;
        // Plan eviction before allocation. The queue stays intact on allocation
        // failure or when other next hops own all of the remaining credit.
        size_t reclaim = 0;
        auto* keep = peer.head;
        if (!resolved)
            while (peer.bytes - reclaim > settings.unresolved_bytes - charge) {
                reclaim += keep->charge();
                keep = keep->next;
            }
        if (bytes_ - reclaim > settings.queue_bytes - charge)
            return nullptr;
        auto* storage = malloc(charge);
        if (!storage)
            return nullptr;
        auto* packet = new (storage)
            EgressDatagram{&peer,  nullptr,     nullptr,  nullptr,  nullptr,
                           source, destination, next_hop, expires,  unsigned(payload.size),
                           0,      0,           0,        protocol, hop_limit};
        if (payload.size)
            memcpy(packet->data(), payload.data, payload.size);
        while (peer.head != keep)
            retire(*peer.head);
        packet->previous = peer.tail;
        (peer.tail ? peer.tail->next : peer.head) = packet;
        peer.tail = packet;

        auto* older = newest_;
        while (older && older->expires > expires)
            older = older->older;
        auto* newer = older ? older->newer : oldest_;
        (older ? older->newer : oldest_) = packet;
        (newer ? newer->older : newest_) = packet;
        packet->older = older;
        packet->newer = newer;
        peer.bytes += charge;
        bytes_ += charge;
        if (resolved)
            ready(peer);
        return packet;
    }

    void expire(uint64_t now, unsigned batch) {
        while (batch-- && oldest_ && now >= oldest_->expires)
            retire(*oldest_);
    }

    void clear() {
        while (oldest_)
            retire(*oldest_);
    }
};
}
