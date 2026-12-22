// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/block.hpp>
#include <kernel/owned_array.hpp>

namespace kernel::nvme {
// Bounded first profile: ordinary NVM command set, 4-KiB host pages, PRPs.
constexpr unsigned page_bytes = 4096, max_transfer = 8 * 1024 * 1024;
constexpr unsigned namespace_ids_per_page = page_bytes / sizeof(uint32_t);

/** Checked controller limits; queue and MMIO allocation still require ownership. */
struct Capability {
    uint32_t queue_entries = 0;     ///< Full CAP.MQES + 1, before DMA-budget negotiation.
    uint32_t io_doorbell_pairs = 0; ///< Complete I/O queue pairs addressable in the BAR.
    uint32_t doorbell_stride = 0;   ///< Byte spacing, checked against the owned BAR.
    uint64_t transition_ns = 0;     ///< CAP.TO-derived enable/disable deadline interval.
};

/** Validate copied registers; success publishes output, failure leaves it unchanged. */
bool capability(uint64_t cap, uint32_t version, uint64_t bar_bytes, Capability&);

/** Copied Identify data; strings and namespace counts confer no authority. */
struct ControllerIdentity {
    char serial[21]{}, model[41]{};
    uint32_t namespaces = 0;     ///< Advertised NN, not the number of admitted active IDs.
    uint32_t transfer_bytes = 0; ///< Minimum of bounded driver policy and nonzero MDTS.
    bool volatile_cache = false;
};

/** Decode exactly one Identify page, including required SQE/CQE sizes. */
bool identify_controller(const uint8_t*, size_t, ControllerIdentity&);

/** One conventional, unshared namespace; identifiers do not grant access. */
struct NamespaceIdentity {
    block::Geometry geometry{};
    uint8_t nguid[16]{}, eui64[8]{}; ///< Exact on-wire bytes; all-zero means unavailable.
};

/** Reject shared/metadata/protected formats and overflowing namespace capacities. */
bool identify_namespace(const uint8_t*, size_t, const ControllerIdentity&, NamespaceIdentity&);

/** Decode one active-ID page after `after`. Output is unchanged on failure. */
bool namespace_list(const uint8_t*, size_t, uint32_t after, uint32_t* ids, size_t capacity,
                    size_t& count);

/** Little-endian x86 command bytes; zero initialization keeps reserved fields clear. */
struct Command {
    uint32_t words[16]{};
};

static_assert(sizeof(Command) == 64);

/// Aligned data pages following prepaid PRP list pages in one owned IOVA window.
constexpr unsigned list_pages(unsigned bytes) {
    const unsigned pages = bytes / page_bytes + bool(bytes % page_bytes);
    constexpr unsigned entries = page_bytes / sizeof(uint64_t);
    return pages <= 2 ? 0 : (pages - 2 + entries - 2) / (entries - 1);
}

struct Prps {
    uint64_t first = 0, second = 0;
};

/// Write only hardware-consumed entries. An intermediate list ends in a link.
bool prps(uint64_t window, uint64_t* lists, unsigned transfer_limit, unsigned bytes, Prps&);
/** Encode Read/Write/Flush only; caller retains admitted PRPs through retirement. */
bool encode_io(uint32_t nsid, uint16_t cid, const block::Geometry&, const block::Request&,
               const Prps&, Command&);
}

namespace kernel::nvme {
/** Controller-written CQE. Read phase first, then acquire before other fields. */
struct Completion {
    uint32_t result, reserved;
    uint16_t sq_head, sq_id, cid, status;
};

static_assert(sizeof(Completion) == 16);

/// Contiguous SQ and CQ followed by one negotiated staging window per CID.
struct QueueLayout {
    unsigned depth = 0, cq_page = 0, staging_page = 0, pages = 0;
};

QueueLayout queue_layout(unsigned mqes_entries, unsigned slot_pages, uint64_t budget_pages);

/**
 * Caller-serialized hardware ring bookkeeping, separate from block tickets.
 * Reserve a CID before publishing its SQE and retain backing until completion.
 * Unknown/duplicate completions poison the queue permanently. Reset/reuse needs
 * independent hardware retirement proof; this class provides none.
 * @see [Queue ownership and limits](nvme.md)
 */
class QueueState {
public:
    /** Initialize once with bounded depth; queue zero denotes the admin queue. */
    bool initialize(unsigned depth, uint16_t qid);
    /** Claim one empty SQ slot and an unused CID. No doorbell is written here. */
    bool reserve(uint16_t cid, uint16_t& at);
    /** Validate one acquired CQE, advance head/phase and retire exactly its CID. */
    bool complete(const Completion&);

    bool available() const {
        return depth_ && !failed_ && (tail_ + 1) % depth_ != sq_head_;
    }

    unsigned tail() const {
        return tail_;
    }

    unsigned head() const {
        return cq_head_;
    }

    bool phase() const {
        return phase_;
    }

    bool failed() const {
        return failed_;
    }

    unsigned outstanding() const {
        return outstanding_;
    }

private:
    unsigned depth_ = 0, tail_ = 0, sq_head_ = 0, cq_head_ = 0, outstanding_ = 0;
    uint16_t qid_ = 0;
    bool phase_ = true, failed_ = false;

    struct Entry {
        bool live = false, consumed = false; // Indexed by CID.
        uint16_t slot_cid = 0;               // Indexed by submission ring position.
    };

    OwnedArray<Entry> entries_;
};
}
