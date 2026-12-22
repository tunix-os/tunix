// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include "internet/wire.hpp"
#include "byte_budget.hpp"
#include "configuration/buffer.hpp"

namespace network {
/** One address family's reassembly budget across the provider's receive owners. */
class FragmentBudget : public ByteBudget {
public:
    static constexpr uint64_t default_bytes = 4ull * 1024 * 1024;

    explicit FragmentBudget(uint64_t limit = default_bytes) : ByteBudget(limit) {}
};

namespace fragments {
using internet::Bytes;

enum class Result { pending, complete, rejected, full };

struct Piece {
    Bytes payload, prefix; ///< Only a first fragment supplies a prefix.
    size_t offset, maximum;
    uint64_t layout; ///< Family-specific invariant checked across the queue.
    unsigned ecn;
    bool more, valid;
};

struct Complete {
    size_t size;
    unsigned ecn;
};

/** Owner-local fragment index and expiration FIFO. Each record charges its
 * backing to the family budget. A poison record keeps its original expiry
 * and releases all packet bytes immediately. */
template <class Key, uint64_t Lifetime, size_t Trailer, size_t QuoteLimit> class Queue {
    static constexpr size_t page_bytes = 4096;
    static constexpr size_t pages_per_packet = (UINT16_MAX + page_bytes - 1) / page_bytes;

    struct Page {
        // IP fragment offsets are multiples of eight. Only a terminal
        // fragment may cover a partial final unit.
        uint8_t present[page_bytes / 64];
        uint8_t data[page_bytes];

        bool contains(size_t unit) const {
            return present[unit / 8] & (1u << (unit % 8));
        }

        void remember(size_t unit) {
            present[unit / 8] |= uint8_t(1u << (unit % 8));
        }
    };

    struct Entry {
        Entry *hash_next{}, *previous_expiry{}, *next_expiry{};
        Key key{};
        uint64_t deadline{}, layout{};
        uint32_t bytes{}, highest{}, end{}, maximum{}, prefix_size{};
        uint16_t first_size{};
        uint8_t ecn{};
        bool poisoned{}, last{};
        uint8_t* header{};
        Page* pages[pages_per_packet]{};
    };

    FragmentBudget& budget_;
    Entry **buckets_{}, *head_{}, *tail_{};
    size_t bucket_count_{}, entries_{};
    uint64_t seed_{};

    size_t bucket(const Key& key, size_t size) const {
        return key.hash(seed_) & (size - 1);
    }

    void* acquire(size_t bytes) {
        if (!budget_.charge(bytes))
            return nullptr;
        auto* memory = malloc(bytes);
        if (!memory)
            budget_.release(bytes);
        return memory;
    }

    void release(void* memory, size_t bytes) {
        if (memory) {
            free(memory);
            budget_.release(bytes);
        }
    }

    bool grow_index() {
        if (entries_ < bucket_count_)
            return true;
        if (bucket_count_ > SIZE_MAX / (2 * sizeof(*buckets_)))
            return false;
        const size_t size = bucket_count_ ? 2 * bucket_count_ : 16;
        auto** index = static_cast<Entry**>(acquire(size * sizeof(*buckets_)));
        if (!index)
            return false;
        memset(index, 0, size * sizeof(*buckets_));
        for (auto* entry = head_; entry; entry = entry->next_expiry) {
            auto& chain = index[bucket(entry->key, size)];
            entry->hash_next = chain;
            chain = entry;
        }
        release(buckets_, bucket_count_ * sizeof(*buckets_));
        buckets_ = index;
        bucket_count_ = size;
        return true;
    }

    void release_index_if_empty() {
        if (entries_)
            return;
        release(buckets_, bucket_count_ * sizeof(*buckets_));
        buckets_ = nullptr;
        bucket_count_ = 0;
    }

    void publish(Entry& entry) {
        auto& chain = buckets_[bucket(entry.key, bucket_count_)];
        entry.hash_next = chain;
        chain = &entry;
        entry.previous_expiry = tail_;
        (tail_ ? tail_->next_expiry : head_) = &entry;
        tail_ = &entry;
        ++entries_;
    }

    void release_payload(Entry& entry) {
        release(entry.header, entry.prefix_size);
        entry.header = nullptr;
        for (auto*& page : entry.pages) {
            release(page, sizeof(Page));
            page = nullptr;
        }
    }

    void retire(Entry& entry) {
        auto** link = &buckets_[bucket(entry.key, bucket_count_)];
        while (*link != &entry)
            link = &(*link)->hash_next;
        *link = entry.hash_next;
        (entry.previous_expiry ? entry.previous_expiry->next_expiry : head_) = entry.next_expiry;
        (entry.next_expiry ? entry.next_expiry->previous_expiry : tail_) = entry.previous_expiry;
        release_payload(entry);
        release(&entry, sizeof(Entry));
        --entries_;
        release_index_if_empty();
    }

    static void copy_payload(const Entry& entry, uint8_t* output, size_t bytes) {
        for (size_t offset = 0; offset < bytes; offset += page_bytes) {
            const auto remaining = bytes - offset;
            memcpy(output + offset, entry.pages[offset / page_bytes]->data,
                   remaining < page_bytes ? remaining : page_bytes);
        }
    }

    // Prepay every missing page and the first-fragment prefix before modifying
    // the queue. Pressure then leaves an existing queue and its bytes intact.
    bool retain(Entry& entry, const Piece& piece, size_t end) {
        const size_t start = piece.offset;
        const size_t first_page = start / page_bytes, last_page = (end - 1) / page_bytes;
        Page* acquired[pages_per_packet]{};
        uint8_t* header = nullptr;
        if (!start) {
            header = static_cast<uint8_t*>(acquire(piece.prefix.size));
            if (!header)
                return false;
        }
        for (size_t i = first_page; i <= last_page; ++i)
            if (!entry.pages[i]) {
                auto* page = static_cast<Page*>(acquire(sizeof(Page)));
                if (!page) {
                    for (size_t undo = first_page; undo < i; ++undo)
                        release(acquired[undo], sizeof(Page));
                    release(header, piece.prefix.size);
                    return false;
                }
                memset(page->present, 0, sizeof(page->present));
                acquired[i] = page;
            }

        for (size_t i = first_page; i <= last_page; ++i)
            if (acquired[i])
                entry.pages[i] = acquired[i];
        for (size_t offset = start; offset < end;) {
            auto& page = *entry.pages[offset / page_bytes];
            const auto local = offset % page_bytes;
            const auto room = page_bytes - local;
            const auto remaining = end - offset;
            const auto bytes = remaining < room ? remaining : room;
            memcpy(page.data + local, piece.payload.data + offset - start, bytes);
            for (size_t at = local; at < local + bytes; at += 8)
                page.remember(at / 8);
            offset += bytes;
        }
        if (header) {
            memcpy(header, piece.prefix.data, piece.prefix.size);
            entry.prefix_size = piece.prefix.size;
            entry.header = header;
            entry.first_size = piece.payload.size;
        }
        return true;
    }

public:
    uint64_t overlaps{}, expired{}, refused{};

    explicit Queue(FragmentBudget& budget) : budget_(budget) {}

    Queue(const Queue&) = delete;
    Queue& operator=(const Queue&) = delete;

    ~Queue() {
        clear();
    }

    void seed(uint64_t value) {
        if (!entries_)
            seed_ = value;
    }

    /** Borrowed quote views live only through the callback. The callback
     * cannot reenter the queue. A due deadline survives a full expiry turn. */
    template <class Expired>
    void tick(uint64_t now, configuration::Buffer<uint8_t>& scratch, Expired notify) {
        constexpr unsigned batch = 32;
        for (unsigned i = 0; i < batch && head_ && now >= head_->deadline; ++i) {
            auto& entry = *head_;
            ++expired;
            if (entry.header) {
                const size_t bytes = entry.first_size < QuoteLimit ? entry.first_size : QuoteLimit;
                if (scratch.reserve(entry.prefix_size + bytes)) {
                    auto* payload = scratch.entries + entry.prefix_size;
                    memcpy(scratch.entries, entry.header, entry.prefix_size);
                    copy_payload(entry, payload, bytes);
                    notify(entry.key, Bytes{scratch.entries, entry.prefix_size},
                           Bytes{payload, bytes});
                }
            }
            retire(entry);
        }
    }

    void clear() {
        while (head_)
            retire(*head_);
    }

    size_t live() const {
        return entries_;
    }

    uint64_t deadline() const {
        return head_ ? head_->deadline : UINT64_MAX;
    }

    /** Completes into caller-owned scratch. The caller applies the family's
     * header edits before consuming the assembled packet. */
    Result insert(const Key& key, const Piece& piece, uint64_t now,
                  configuration::Buffer<uint8_t>& output, Complete& complete) {
        Entry* entry = nullptr;
        if (bucket_count_)
            for (auto* node = buckets_[bucket(key, bucket_count_)]; node; node = node->hash_next)
                if (node->key == key) {
                    entry = node;
                    break;
                }
        auto refuse = [&] {
            if (entry) {
                entry->poisoned = true;
                release_payload(*entry);
            }
            ++refused;
            return Result::rejected;
        };
        auto full = [&] {
            ++refused;
            return Result::full;
        };

        if (!piece.valid || piece.offset % 8 || (!piece.offset && !piece.more) ||
            piece.maximum > UINT16_MAX || piece.offset > piece.maximum ||
            (piece.more && piece.payload.size % 8) ||
            (!piece.offset && (!piece.prefix.data || piece.prefix.size <= Trailer)) ||
            !piece.payload.data || !piece.payload.size ||
            piece.payload.size > piece.maximum - piece.offset)
            return refuse();

        const size_t end = piece.offset + piece.payload.size;
        const auto ecn = piece.ecn;
        if (entry) {
            if (entry->poisoned || now >= entry->deadline)
                return Result::rejected;
            // In IPv4 the first fragment establishes the true header length
            // and may narrow the payload bound after a later piece arrived.
            if (piece.layout != entry->layout || end > entry->maximum ||
                entry->highest > piece.maximum || (!ecn != !entry->ecn) ||
                (ecn && entry->ecn && ecn != 3 && entry->ecn != 3 && ecn != entry->ecn) ||
                (entry->last && (end > entry->end || (piece.more && end >= entry->end))) ||
                (!piece.more && ((entry->last && end != entry->end) || end < entry->highest)))
                return refuse();
            for (size_t at = piece.offset; at < end; at += 8)
                if (const auto* page = entry->pages[at / page_bytes];
                    page && page->contains((at % page_bytes) / 8)) {
                    ++overlaps;
                    return refuse();
                }
            if (!retain(*entry, piece, end))
                return full();
        } else {
            auto* storage = acquire(sizeof(Entry));
            if (!storage)
                return full();
            entry = new (storage) Entry{};
            entry->key = key;
            entry->layout = piece.layout;
            entry->maximum = piece.maximum;
            entry->ecn = ecn;
            // Owner time is monotonic, so equal lifetimes preserve FIFO order.
            entry->deadline = now <= UINT64_MAX - Lifetime ? now + Lifetime : UINT64_MAX;
            if (!retain(*entry, piece, end) || !grow_index()) {
                release_payload(*entry);
                release(entry, sizeof(Entry));
                return full();
            }
            publish(*entry);
        }

        if (ecn == 3)
            entry->ecn = 3;
        if (piece.maximum < entry->maximum)
            entry->maximum = piece.maximum;
        entry->bytes += piece.payload.size;
        if (end > entry->highest)
            entry->highest = end;
        if (!piece.more) {
            entry->last = true;
            entry->end = end;
        }
        if (!entry->header || !entry->last || entry->bytes != entry->end)
            return Result::pending;
        const size_t prefix = entry->prefix_size - Trailer;
        const size_t length = prefix + entry->end;
        if (!output.reserve(length)) {
            retire(*entry);
            return full();
        }
        memcpy(output.entries, entry->header, prefix);
        copy_payload(*entry, output.entries + prefix, entry->end);
        complete = {length, entry->ecn};
        retire(*entry);
        return Result::complete;
    }
};
}
}
