// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <tunix/nic_queue.h>
#include <stddef.h>
#include <stdint.h>

namespace network::nic {
/** Private controlled NIC/network transport. See nic-contract.md.
 * Fixed-width little-endian fields; receivers snapshot before validation.
 * These records contain no process pointers or DMA addresses.
 */
constexpr uint32_t version = 1;
constexpr uint64_t shared_notifications = 1; ///< SETUP feature: directional cursor-page bells.
constexpr uint64_t tcp4_segmentation = 2; ///< Negotiated TX-only TCPv4 segmentation.
constexpr unsigned tso_stride = 16384; ///< Bounded DMA aggregate, including link/transport headers.
constexpr uint32_t min_entries = TU_NIC_QUEUE_MIN_ENTRIES, max_entries = TU_NIC_QUEUE_MAX_ENTRIES;

enum class Operation : uint16_t { transmit = 1, receive_post = 2 };

/** One producer-owned SQ slot. A consumed valid request reserves one CQ slot.
 * request is nonzero and strictly increasing within this queue incarnation.
 * cookie is uninterpreted correlation data, never identity or authority.
 */
struct Submission {
    uint64_t request;
    uint64_t cookie;
    uint64_t lease;
    uint32_t buffer;
    uint32_t offset;
    uint32_t length;
    Operation operation;
    uint16_t flags;       ///< Negotiated tcp4_segmentation on TX, otherwise zero.
    uint64_t reserved[3]; ///< MSS in word zero for segmentation. All other words zero.
};

/** Exactly one terminal result per consumed valid SQE while the queue is live.
 * error is zero or a positive native errno, never a partial-frame success.
 * Unnegotiated packet metadata is zero. Failure returns length zero.
 */
struct Completion {
    uint64_t request;
    uint64_t cookie;
    uint64_t lease;
    uint32_t buffer;
    uint32_t length;
    uint32_t error;
    uint32_t flags; ///< Zero in the initial profile.
    uint64_t reserved[3];
};

/** Admission identity supplied by controlled setup, never by a packet header.
 * attachment changes on replacement; queue identifies one direction's SQ/CQ.
 */
struct Identity {
    uint64_t driver_instance;
    uint64_t attachment;
    uint64_t queue;
};

/** Separate producer/consumer pages carry one such cache-line-sized cursor.
 * Only its owner writes it. Counter arithmetic is unsigned modulo 2^64;
 * negotiated capacity is a power of two no larger than max_entries.
 */
struct alignas(64) Cursor {
    uint64_t sequence;
    uint64_t reserved[7];
};

static_assert(sizeof(Submission) == 64 && alignof(Submission) == 8);
static_assert(offsetof(Submission, operation) == 36);
static_assert(offsetof(Submission, reserved) == 40);
static_assert(sizeof(Completion) == 64 && alignof(Completion) == 8);
static_assert(offsetof(Completion, error) == 32);
static_assert(offsetof(Completion, reserved) == 40);
static_assert(sizeof(Identity) == 24);
static_assert(sizeof(Cursor) == 64 && alignof(Cursor) == 64);
}

namespace network::nic {
enum class ControlOperation : uint16_t {
    setup = 1,
    register_buffer = 2,
    unregister_buffer = 3,
    cancel = 4,
    drain = 5,
    close = 6,
    query = 7,
    register_bank = 8,
    unregister_bank = 9
};

/** Fixed control envelope. Payload/ancillary counts are operation-specific.
 * Request numbers increase independently from data requests. Replies echo them.
 * Nonzero error occurs only on replies; flags is 0 for request, 1 for reply.
 */
struct Control {
    uint32_t abi_version;
    ControlOperation operation;
    uint16_t flags;
    uint64_t request;
    Identity identity;
    uint32_t payload_bytes;
    uint32_t error;
    uint64_t reserved[2];
};

/** Setup fixes one direction. Kernel enrollment supplies six disjoint components:
 * SQ/CQ entries and cursors in two backing objects grouped by write owner.
 * SETUP carries no handles; ATTACH validates the bundle and authenticated peer.
 */
struct Setup {
    uint32_t entries;
    uint32_t direction; ///< 1=TX, 2=RX.
    uint32_t max_frame;
    uint32_t max_buffers;
    uint64_t features; ///< TX negotiation for directional notifications and TCPv4 segmentation.
    uint64_t reserved;
};

/** Exactly one shared-object handle accompanies registration, never a numeric FD
 * in the payload. The registered interval is checked against that object's size.
 */
struct RegisterBuffer {
    uint32_t buffer;
    uint32_t access; ///< 1=driver read (TX), 2=driver write (RX).
    uint64_t offset;
    uint64_t extent;
    uint64_t reserved;
};

// A bank registers a whole fixed object as contiguous, disjoint packet slots.
constexpr unsigned packet_stride = 2048;

struct Bank {
    uint32_t first, count;
};
struct Cancel {
    uint64_t target_request; ///< Data request in the envelope's queue.
    uint64_t reserved;
};

static_assert(sizeof(Control) == 64 && offsetof(Control, identity) == 16);
static_assert(offsetof(Control, payload_bytes) == 40);
static_assert(sizeof(Setup) == 32 && sizeof(RegisterBuffer) == 32);
static_assert(sizeof(Cancel) == 16 && sizeof(Bank) == 8);
}

namespace network::nic {
struct Statistics { uint64_t tx, rx, dropped, peak_tx; };
static_assert(sizeof(Statistics) == 32);
}
