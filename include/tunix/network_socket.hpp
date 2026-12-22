// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stddef.h>
#include <stdint.h>
#include "resolver.h"

namespace network::socket {
constexpr uint32_t version = 1;
enum class Operation : uint16_t {
    create = 1,
    bind = 2,
    connect = 3,
    listen = 4,
    accept = 5,
    send = 6,
    receive = 7,
    shutdown = 8,
    local_name = 9,
    peer_name = 10,
    get_option = 11,
    set_option = 12,
    cancel = 13,
    release = 14,
    acknowledge = 15,
    attach_direct = 16, ///< Kernel-only mapping enrollment; never accepted from shared requests.
    detach_direct = 17,
    management = 18, ///< Copied administrative descriptor; never accepted by direct lanes.
    attach_receive_window = 19, ///< Kernel-only extension of an existing read binding.
    attach_transmit_window = 20, ///< Kernel-admitted client-writable TCP staging area.
    management_vector = 21 ///< Kernel-pinned read-only administrative record vector.
};

/** Internal broker envelope, never a caller-selected replacement for FD rights.
 * Broker stamps endpoint and incarnation from the pinned open-file description.
 * No application pointers or numeric file descriptors cross the service boundary.
 */
struct Request {
    uint32_t abi_version;
    Operation operation;
    uint16_t flags;
    uint64_t request;
    uint64_t endpoint;
    uint64_t incarnation;
    uint64_t cookie;
    uint32_t payload_bytes;
    uint32_t reserved;
    uint64_t argument[2];
};

enum class Outcome : uint16_t { rejected_no_effect = 1, completed = 2, unknown = 3, offered = 4 };

/** Offered reserves an accept/read result until acknowledge or cancellation.
 * error and result follow operation semantics, not Linux binary errno values.
 */
struct Reply {
    uint32_t abi_version;
    Operation operation;
    Outcome outcome;
    uint64_t request;
    uint64_t endpoint;
    uint64_t incarnation;
    uint64_t cookie;
    uint32_t error;
    uint32_t payload_bytes;
    uint64_t result;
    uint64_t token;
};

/** Canonical IPv4 address. Address and port arrays are network byte order;
 * reserved is zero. Never serialize host sockaddr padding across IPC.
 */
struct Address {
    uint8_t address[4];
    uint8_t port[2];
    uint8_t reserved[2];
};

/** Additive IPv6 envelope. Scope names an admitted interface index for scoped
 * addresses; flow labels and host sockaddr padding do not cross this boundary.
 * IPv4 envelopes retain their original size and meaning. */
struct Address6 {
    uint8_t address[16]; ///< Network-order IPv6 bits; mapped IPv4 is unsupported.
    uint8_t port[2]; ///< Network-order transport port.
    uint8_t reserved[2]; ///< Must be zero.
    uint32_t scope; ///< Admitted interface ID for link-local addresses; otherwise zero.
};

/** IPv6 receive prefix, with the same MSG_TRUNC/offer rules as Datagram. */
struct Datagram6 {
    Address6 peer; ///< Actual source retained through receive acknowledgement.
    uint32_t original_length; ///< Full datagram length before caller truncation.
    uint32_t flags; ///< Bit zero denotes truncation; other bits are reserved.
};
static_assert(sizeof(Address6) == 24 && sizeof(Datagram6) == 32);

/** UDP receive payload prefix; original length allows MSG_TRUNC reporting even
 * when the API returns only the copied byte count. flags bit0 means truncated.
 */
/** Trusted owner-local UDP send hint. Public broker sends cannot select it.
 * Atomic DF datagrams use no fragment-ID lease and fail if the path is too small.
 */
inline constexpr uint64_t internal_atomic_datagram = 4;

struct Datagram {
    Address peer;
    uint32_t original_length;
    uint32_t flags;
};

static_assert(sizeof(Datagram) == 16);
static_assert(sizeof(Request) == 64 && offsetof(Request, argument) == 48);
static_assert(sizeof(Reply) == 64 && offsetof(Reply, token) == 56);
static_assert(sizeof(Address) == 8);
}

namespace network::socket {
/** Copied kernel/provider channel. Only an authenticated network role can bind,
 * fetch, reply or publish readiness. uid/cookie/incarnation are kernel stamps.
 * Applications supply no pointers, provider addresses or PID-selected authority
 * in broker envelopes. The kernel stamps any mapping admitted to a request. */
constexpr unsigned maximum_payload = 8192;
inline constexpr unsigned ipv4_udp_payload = UINT16_MAX - 20 - 8;
inline constexpr unsigned ipv6_udp_payload = UINT16_MAX - 8; // Ordinary, non-jumbo IPv6.
inline constexpr unsigned maximum_datagram_record = ipv6_udp_payload + sizeof(Datagram6);
inline constexpr unsigned resolver_paged_kind = 7;
inline constexpr unsigned resolver_target_pages_kind = 8;

constexpr bool resolver_names(unsigned type) {
    return type == TU_RESOLVE_CNAME || type == TU_RESOLVE_PTR;
}

constexpr unsigned resolver_kind(const tunix_resolve_query& query) {
    if (query.flags & TUNIX_RESOLVE_PAGED)
        return resolver_names(query.type) ? resolver_target_pages_kind : resolver_paged_kind;
    return query.type == TU_RESOLVE_ADDRESSES ? 4 : 3;
}

constexpr bool resolver_endpoint(uint64_t kind) {
    return kind == 3 || kind == 4 || kind == resolver_paged_kind ||
           kind == resolver_target_pages_kind;
}

/** Kernel socket defaults delivered with a public UDP CREATE. */
struct DatagramBuffers {
    uint32_t receive, send;
};
enum class Control : unsigned {
    bind_provider,  ///< Signed role enrolls exact incarnation and a power-of-two owner count.
    next,           ///< Nonblocking fetch of a copied command or prepaid final release.
    reply,          ///< Complete one request. Scope points to a large UDP offer's packet bytes.
    readiness,      ///< Ordered level-state publication for one provider endpoint.
    context,        ///< Select a provider using a process-local connection capability.
    wake,           ///< Advisory notification only; never creates readiness or authority.
    unbind_provider, ///< Permanently retire this incarnation before worker backing is freed.
    capture_event,   ///< Signed provider captures advisory broker generation before scanning.
    wait_event,      ///< Park if scope still equals captured generation; address must be zero.
    management_open,
    management_request,
    resolver_start, ///< Unprivileged lookup handle through the selected network context.
    families,       ///< Read configured non-loopback families in the selected context.
    publish_families, ///< Exact signed provider publishes its configured family mask.
    direct_complete,  ///< Response sequences are published; wake shared-I/O waiters.
    take_work,       ///< Capture pending direct owner hints and copied-work availability.
    management_vector,
    fetch_datagram, ///< Exact fetched send request. Scope is the provider's destination VA.
    take_work_batch ///< Dequeue an advisory batch of owner indices without a packed owner mask.
};
inline constexpr unsigned copied_work = 1u << 16; // Lower bits select logical socket owners.
inline constexpr unsigned legacy_owners = 16;
inline constexpr unsigned ipv4_identification_values = 1u << 16;

/** The batch length is a transfer quantum. work_more tells the dispatcher to
 * fetch again without parking. Copied-command readiness is independent. */
struct WorkBatch {
    static constexpr unsigned maximum = 64;
    static constexpr unsigned more = 1, copied = 2;
    uint32_t count = 0, flags = 0;
    uint32_t owners[maximum]{};
};

/** Valid only until the provider replies. The address is a broker-created
 * read-only alias of a sealed object in the exact provider's address space. */
struct ManagementVector {
    uint64_t address, generation, interface_id, attachment, count;
    uint32_t kind, mode;
};

struct Message {
    Request request{};
    Reply reply{};
    uint64_t uid{};            ///< Kernel-stamped effective UID for bind permission checks.
    uint64_t readiness{};      ///< POLLIN/OUT/ERR/HUP level, not an edge notification.
    uint64_t state_endpoint{}; ///< Nonrecycled provider endpoint for independent state updates.
    uint64_t state_sequence{}; ///< Owner-monotonic order across replies and state updates.
    uint64_t reserved{};       ///< Must be zero; changes require an ABI review.
    /** Large UDP sends fetch their entire data separately. Large receive
     * offers keep only the datagram metadata inline and borrow packet bytes. */
    uint8_t data[maximum_payload]{};
};
}
