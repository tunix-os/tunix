#pragma once
#include "wire.hpp"
#include "../configuration/buffer.hpp"

namespace network::ipv6 {
/** One link/owner's bounded RFC 8200 fragment storage. The key is source,
 * destination and identification; Next Header is checked, not added to the key.
 * Overlaps poison the entire key until its original 60-second deadline. */
template <unsigned Slots = 8, unsigned Capacity = 65535> class Reassembly {
    static_assert(Capacity <= 65535);

    struct Entry {
        bool active{}, poisoned{}, first{}, last{};
        Address source, destination;
        uint32_t identification{};
        uint64_t deadline{};
        uint32_t bytes{}, highest{}, end{};
        uint32_t header_size{}, previous{};
        uint16_t first_size{};
        uint8_t next{}, ecn{}, fragment[8]{};
        configuration::Buffer<uint8_t> header;
        uint8_t data[Capacity]{}, present[(Capacity + 7) / 8]{};
    } entries_[Slots]{};

    /** RFC 7112 requires the first fragment to contain the complete header
     * chain. Unknown upper protocols still need one byte, while TCP's data
     * offset and UDP/ICMP fixed headers must fit that first fragment. */
    static bool complete_headers(uint8_t next, Bytes bytes) {
        size_t at = 0;
        while (next == 60 || next == 43) {
            if (bytes.size - at < 8)
                return false;
            const size_t length = (size_t(bytes.data[at + 1]) + 1) * 8;
            if (length > bytes.size - at)
                return false;
            next = bytes.data[at];
            at += length;
        }
        if (next == 44 || next == 0 || next == 50 || next == 51)
            return false;
        if (next == 59)
            return true;
        const auto remaining = bytes.size - at;
        if (next == 6)
            return remaining >= 20 && (bytes.data[at + 12] >> 4) >= 5 &&
                   size_t(bytes.data[at + 12] >> 4) * 4 <= remaining;
        return remaining >= ((next == 17 || next == 58) ? 8u : 1u);
    }

public:
    enum class Result { pending, complete, rejected, full };
    uint64_t overlaps{}, expired{}, refused{};

    /** The first fragment permits a Time Exceeded quote. Poisoned identities
     * expire silently; a hostile overlap cannot solicit a diagnostic reply. */
    template <class Expired> void tick(uint64_t now, Expired notify) {
        for (auto& entry : entries_)
            if (entry.active && now >= entry.deadline) {
                entry.active = false;
                ++expired;
                if (entry.first && !entry.poisoned)
                    notify(Bytes{entry.header.entries, entry.header_size},
                           Bytes{entry.fragment, sizeof(entry.fragment)},
                           Bytes{entry.data, entry.first_size});
                entry.header.clear();
            }
    }

    void tick(uint64_t now) {
        tick(now, [](Bytes, Bytes, Bytes) {});
    }

    void clear() {
        for (auto& entry : entries_) {
            entry.active = false;
            entry.header.clear();
        }
    }

    uint64_t deadline() const {
        uint64_t next = UINT64_MAX;
        for (const auto& entry : entries_)
            if (entry.active && entry.deadline < next)
                next = entry.deadline;
        return next;
    }

    /** Grow the reassembled view only on completion. It belongs to the caller
     * and is independent of the fragment cache once published. */
    Result insert(const Packet& packet, uint64_t now, configuration::Buffer<uint8_t>& output,
                  size_t& size) {
        Entry* entry = nullptr;
        Entry* available = nullptr;
        for (auto& candidate : entries_) {
            if (!candidate.active && !available)
                available = &candidate;
            if (candidate.active && candidate.source == packet.source &&
                candidate.destination == packet.destination &&
                candidate.identification == packet.identification)
                entry = &candidate;
        }
        auto refuse = [&] {
            if (entry) {
                entry->poisoned = true;
                entry->header.clear();
            }
            ++refused;
            return Result::rejected;
        };
        const size_t end = packet.fragment_offset + packet.payload.size;
        if (!packet.fragmented || (!packet.fragment_offset && !packet.more_fragments) ||
            packet.fragment_header < header_bytes ||
            packet.fragment_previous >= packet.fragment_header || !packet.payload.size ||
            !packet.original.data || packet.original.size < size_t(packet.fragment_header) + 8 ||
            end > Capacity || end + packet.fragment_header - header_bytes > UINT16_MAX ||
            (packet.more_fragments && packet.payload.size % 8))
            return refuse();
        if (!entry) {
            if (!available) {
                ++refused;
                return Result::full;
            }
            entry = available;
            *entry = {};
            entry->active = true;
            entry->source = packet.source;
            entry->destination = packet.destination;
            entry->identification = packet.identification;
            entry->next = packet.next;
            entry->header_size = packet.fragment_header;
            entry->previous = packet.fragment_previous;
            entry->ecn = packet.traffic_class & 3;
            entry->deadline = now + 60000000000ull;
        }
        auto& current = *entry;
        if (current.poisoned || now >= current.deadline)
            return Result::rejected;
        const unsigned ecn = packet.traffic_class & 3;
        if (packet.next != current.next || packet.fragment_header != current.header_size ||
            packet.fragment_previous != current.previous || (!ecn != !current.ecn) ||
            (ecn && current.ecn && ecn != 3 && current.ecn != 3 && ecn != current.ecn) ||
            (current.last &&
             (end > current.end || (packet.more_fragments && end >= current.end))) ||
            (!packet.more_fragments &&
             ((current.last && end != current.end) || end < current.highest)))
            return refuse();
        if (ecn == 3)
            current.ecn = 3;
        if (!packet.fragment_offset && !complete_headers(packet.next, packet.payload))
            return refuse();
        for (size_t at = packet.fragment_offset; at < end; ++at)
            if (current.present[at / 8] & (1u << (at % 8))) {
                ++overlaps;
                return refuse();
            }
        for (size_t at = packet.fragment_offset; at < end; ++at)
            current.present[at / 8] |= uint8_t(1u << (at % 8));
        memcpy(current.data + packet.fragment_offset, packet.payload.data, packet.payload.size);
        current.bytes += packet.payload.size;
        if (end > current.highest)
            current.highest = end;
        if (!packet.fragment_offset) {
            if (!current.header.reserve(current.header_size))
                return refuse();
            memcpy(current.header.entries, packet.original.data, current.header_size);
            memcpy(current.fragment, packet.original.data + current.header_size, 8);
            current.first_size = packet.payload.size;
            current.first = true;
        }
        if (!packet.more_fragments) {
            current.last = true;
            current.end = end;
        }
        if (!current.first || !current.last || current.bytes != current.end)
            return Result::pending;
        const size_t length = current.header_size + current.end;
        if (!output.reserve(length))
            return refuse();
        auto* assembled = output.entries;
        memcpy(assembled, current.header.entries, current.header_size);
        memcpy(assembled + current.header_size, current.data, current.end);
        assembled[current.previous] = current.next;
        write16(assembled + 4, length - header_bytes);
        assembled[1] = uint8_t((assembled[1] & ~0x30) | (current.ecn << 4));
        size = length;
        current.active = false;
        current.header.clear();
        return Result::complete;
    }
};
}
