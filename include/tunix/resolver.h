#pragma once
#include <stdint.h>

/** Native asynchronous DNS requests, selected through the process network context.
 * These descriptors grant lookup/result access, not network administration or NIC
 * access. See docs/network-dns.md. All name buffers are uncompressed DNS wire
 * labels with a terminal zero, not presentation strings. Unused output bytes are
 * zero. V1 capacities are explicit ABI limits; larger profiles need a new version.
 */
#define TUNIX_RESOLVE_VERSION 1u
#define TUNIX_RESOLVE_NONBLOCK 1u
#define TUNIX_RESOLVE_NAME_BYTES 256u
#define TUNIX_RESOLVE_ADDRESSES 32u
#define TUNIX_RESOLVE_TARGETS 8u

enum tunix_resolve_type {
    TU_RESOLVE_A = 1,
    TU_RESOLVE_CNAME = 5,
    TU_RESOLVE_PTR = 12,
    TU_RESOLVE_AAAA = 28
};

enum tunix_resolve_status {
    TU_RESOLVE_SUCCESS = 0,
    TU_RESOLVE_TIMEOUT = 1,
    TU_RESOLVE_UNAVAILABLE = 2,
    TU_RESOLVE_RESOURCE = 3,
    TU_RESOLVE_CANCELLED = 4,
    TU_RESOLVE_STOPPED = 5,
    TU_RESOLVE_FAILURE = 6
};

enum tunix_resolve_kind { TU_RESOLVE_POSITIVE = 1, TU_RESOLVE_NODATA = 2, TU_RESOLVE_NXDOMAIN = 3 };

/** One immutable question; size/version are mandatory and name_bytes includes
 * the root octet. flags accepts only TUNIX_RESOLVE_NONBLOCK.
 */
struct tunix_resolve_query {
    uint32_t version, size;
    uint16_t type, flags;
    uint32_t name_bytes;
    uint64_t deadline_ns; ///< Absolute CLOCK_MONOTONIC deadline; zero uses service timeout.
    uint8_t name[TUNIX_RESOLVE_NAME_BYTES];
};

/** An owning answer. flags is reserved zero; kind/TTL/counts are zero on failure.
 * aliases counts followed CNAME edges, not an additional returned RRset.
 */
struct tunix_resolve_result {
    uint32_t version, size, status, kind;
    uint16_t type, flags;
    uint32_t ttl, aliases, addresses_count, targets_count, canonical_bytes;
    uint8_t canonical[TUNIX_RESOLVE_NAME_BYTES];
    /// A uses four network-order bytes; AAAA sixteen. Remaining bytes are zero.
    uint8_t addresses[TUNIX_RESOLVE_ADDRESSES][16];
    uint16_t targets_bytes[TUNIX_RESOLVE_TARGETS];
    uint8_t targets[TUNIX_RESOLVE_TARGETS][TUNIX_RESOLVE_NAME_BYTES];
};

/** Scoped upstream identity; interface/attachment both zero selects ordinary routing. */
struct tunix_dns_server {
    uint32_t address;
    uint16_t port, reserved;
    uint64_t interface_id, attachment;
};

/** Native DNS policy carried by TU_NET_RESOLVER on the existing management FD.
 * operation=0 snapshots; operation=1 replaces at the exact generation. Read the
 * defaults before editing. Replacement affects new owner-turn admissions; live
 * jobs keep frozen policy. Limits are per socket owner and cannot exceed prepaid
 * backing. Zero groups/cache entries disables new admission/caching respectively.
 */
struct tunix_dns_config {
    uint64_t generation;
    uint32_t operation, count;
    uint64_t timeout_ns, retry_ns, retry_cap_ns, backpressure_ns;
    uint32_t rounds, udp_payload, aliases, addresses, targets;
    uint32_t groups, waiters, jobs_per_turn, events_per_turn;
    uint32_t scan_steps, completions, stops, cache_entries, reclaim_steps;
    uint32_t positive_ttl, negative_ttl, reserved;
    uint64_t cache_bytes;
    struct tunix_dns_server servers[8];
};

#ifdef __cplusplus
extern "C" {
#endif
/** Return a mandatory-CLOEXEC request FD, or -1/errno. Start reserves a handle;
 * DNS completion (including asynchronous resource/upstream failure) comes from
 * read. poll/select report readiness. read requires sizeof(result), consumes one
 * whole result transactionally, then returns EOF. Failed copyout preserves it.
 * Final close cancels this waiter without cancelling other shared lookups.
 * Provider loss fails the handle; it never selects a replacement service.
 */
int tunix_resolve_start(const struct tunix_resolve_query* query);
#ifdef __cplusplus
}
static_assert(sizeof(tunix_resolve_query) == 280);
static_assert(sizeof(tunix_resolve_result) == 2872);
#endif
