// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <tunix/network_socket.hpp>
#include <tunix/service_io.h>

namespace network::direct {
/** Process-bound data protocol with three mapped regions per peer. Controls
 * belong to individual sockets; request/response pages are shared by members of
 * the same owner lane. The kernel owns Control and mapping addresses; client owns Request, provider owns Response. Sequence publication
 * follows payload writes. Peer bytes are untrusted and must be snapshotted.
 * A batch is ordered, stops at the first short/error result, and never replays.
 * @see [Direct socket contract](network-direct.md)
 */
constexpr unsigned chunks = 4, chunk_bytes = 896, capacity = chunks * chunk_bytes;
enum class Operation : uint32_t { send = 1, receive, commit, cancel, send_window };

/** Single outstanding publication. Send batches concatenate lengths[] in data;
 * UDP uses one chunk of up to capacity bytes, TCP up to four chunk_bytes chunks.
 * Receive uses size as capacity and count=0. Commit/cancel supplies only token.
 */
struct Request {
    uint32_t busy{}, sequence{}; ///< Client-only try lock; release-published nonwrapping sequence.
    Operation operation{};
    uint32_t flags{}, count{}, size{}; ///< Reviewed MSG_* bits, chunk count and total payload/capacity.
    uint64_t token{}; ///< Exact offered read token; zero for data requests.
    uint64_t identity{}; ///< Kernel-admitted membership in this process/provider owner lane.
    socket::Address peer{}; ///< Optional destination value, never a pointer.
    uint32_t destination{}, reserved{}; ///< Destination-present boolean; reserved must be zero.
    uint32_t lengths[chunks]{};
    uint8_t data[capacity]{};
    socket::Address6 peer6{}; ///< Kinds 5/6 only; preserves all IPv4 field offsets.
    // Client-only cache under busy. Old kernels refuse the new mapping request.
    uint64_t tx_identity{}, tx_mapping{};
};

/** Provider publication; the client snapshots and bounds-checks every field. */
struct Response {
    uint32_t sequence{}, size{}; ///< Sequence stays first for kernel parking; size is copied bytes.
    int64_t result{}; ///< Accepted count or native negative errno; UDP MSG_TRUNC may exceed size.
    uint64_t token{}, identity{}; ///< Echo the admitted membership, never a caller pointer.
    socket::Datagram datagram{};
    uint32_t completed{}, reserved{}; ///< Successful send chunks; reserved must be zero.
    uint8_t data[capacity]{};
    socket::Datagram6 datagram6{}; ///< Kinds 5/6; IPv4 metadata remains unchanged.
};

/** Copied only through the authenticated kernel control channel. Addresses are
 * provider virtual addresses created by the common pool; identity never recycles.
 * kind is kernel-stamped: 1/2 are IPv4 stream/datagram, 5/6 IPv6 stream/datagram.
 */
struct Attachment {
    uint64_t control{}, request{}, response{}, identity{};
    uint32_t kind{}, reserved{};
};

static_assert(sizeof(Request) <= 4096 && sizeof(Response) <= 4096);
static_assert(offsetof(Response, sequence) == 0);
}
