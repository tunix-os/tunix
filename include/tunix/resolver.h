// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stdint.h>

/** Native asynchronous DNS requests, selected through the process network context.
 * These descriptors grant lookup/result access, not network administration or NIC
 * access. See docs/network-dns.md. All name buffers are uncompressed DNS wire
 * labels with a terminal zero, not presentation strings. Unused output bytes are
 * zero. Paged reads publish complete RRsets without changing legacy layouts.
 */
#define TUNIX_RESOLVE_VERSION 1u
#define TUNIX_RESOLVE_NONBLOCK 1u
#define TUNIX_RESOLVE_SEARCH 2u
#define TUNIX_RESOLVE_PAGED 4u
#define TUNIX_DNS_DOMAIN_SEARCH 1u
#define TUNIX_DNS_STATIC_SERVERS_MAX 256u
#define TUNIX_DNS_STATIC_ROUTES_MAX 256u
#define TUNIX_RESOLVE_NAME_BYTES 256u
#define TUNIX_RESOLVE_ADDRESSES 32u
#define TUNIX_RESOLVE_TARGETS 8u

enum tunix_resolve_type {
    TU_RESOLVE_A = 1,
    TU_RESOLVE_CNAME = 5,
    TU_RESOLVE_PTR = 12,
    TU_RESOLVE_AAAA = 28,
    TU_RESOLVE_ADDRESSES = 256 ///< Native coupled A/AAAA operation, never a DNS wire type.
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
 * the root octet. flags accepts NONBLOCK and explicit SEARCH.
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

/** Coupled address lookup result, selected by query.type=TU_RESOLVE_ADDRESSES.
 * A/AAAA share one search candidate/scope and deadline. IPv6 bit i identifies
 * addresses[i]; IPv4 occupies its first four bytes. queried is the selected
 * absolute question, distinct from a CNAME canonical target. Unused bytes zero.
 * One positive family may succeed when the other fails. If both answers have
 * different canonical targets, canonical names the shared absolute question.
 */
struct tunix_resolve_addresses_result {
    uint32_t version, size, status, kind;
    uint32_t count, canonical_bytes, queried_bytes, reserved;
    uint64_t ipv6;
    uint8_t canonical[TUNIX_RESOLVE_NAME_BYTES], queried[TUNIX_RESOLVE_NAME_BYTES];
    uint8_t addresses[64][16];
};

#define TUNIX_RESOLVE_PAGE_ADDRESSES 64u

/** A, AAAA or coupled result with TUNIX_RESOLVE_PAGED. Read successive whole
 * pages to EOF. Offsets increase only after successful copyout. A negative
 * answer or lookup failure produces one empty page. IPv6 comes first.
 */
struct tunix_resolve_address_page {
    uint32_t version, size, status, kind;
    uint32_t total, ipv6_total, offset, count, canonical_bytes, queried_bytes;
    uint8_t canonical[TUNIX_RESOLVE_NAME_BYTES], queried[TUNIX_RESOLVE_NAME_BYTES];
    uint8_t addresses[TUNIX_RESOLVE_PAGE_ADDRESSES][16];
};

/** PTR or CNAME with TUNIX_RESOLVE_PAGED. Each successful read advances one
 * bounded page in wire order. An empty result is published once before EOF.
 * ttl is aged at the time of each read. Unused name bytes are zero.
 */
struct tunix_resolve_target_page {
    uint32_t version, size, status, kind;
    uint32_t ttl, aliases, total, offset, count, canonical_bytes;
    uint8_t canonical[TUNIX_RESOLVE_NAME_BYTES];
    uint16_t targets_bytes[TUNIX_RESOLVE_TARGETS];
    uint8_t targets[TUNIX_RESOLVE_TARGETS][TUNIX_RESOLVE_NAME_BYTES];
};

/** Scoped upstream identity; interface/attachment both zero selects ordinary routing. */
struct tunix_dns_server {
    uint32_t address;
    uint16_t port, reserved;
    uint64_t interface_id, attachment;
};

/** An explicit DNS routing suffix. servers selects bits 0..7 of the policy's
 * server array. Zero deliberately makes a suffix unavailable. Matching failure
 * never falls through to less-specific/general servers. SEARCH also contributes
 * this suffix to the ordered search list; zero flags makes it route-only.
 * Names are uncompressed wire labels.
 */
struct tunix_dns_domain {
    uint64_t servers;
    uint32_t name_bytes, flags;
    uint8_t name[TUNIX_RESOLVE_NAME_BYTES];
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
    uint32_t domain_count, ndots; ///< Up to 16 routes, six SEARCH suffixes; ndots 0..15.
    struct tunix_dns_domain domains[16];
};

/** Additive dual-family DNS configuration. V1 layouts stay unchanged. Active
 * families are AF_INET=2 or AF_INET6=10; inactive slots are zero. IPv6 slots keep
 * policy.servers[i].address zero and use addresses6[i]. Interface/attachment
 * constraints and domain masks retain the same meaning across both families. */
struct tunix_dns_config6 {
    uint32_t version, size;
    struct tunix_dns_config policy;
    uint32_t families[8];
    uint8_t addresses6[8][16];
};

/** Local validation policy. VALIDATE allows proven unsigned delegations.
 * REQUIRE accepts only answers secured by a configured trust anchor. */
enum tunix_dnssec_mode {
    TU_DNSSEC_OFF = 0, TU_DNSSEC_VALIDATE = 1, TU_DNSSEC_REQUIRE = 2
};

/** Scalar options shared by a complete variable-length DNS policy. */
struct tunix_dns_options {
    uint64_t timeout_ns, retry_ns, retry_cap_ns, backpressure_ns;
    uint32_t rounds, udp_payload, aliases, addresses, targets;
    uint32_t groups, waiters, jobs_per_turn, events_per_turn;
    uint32_t scan_steps, completions, stops, cache_entries, reclaim_steps;
    uint32_t positive_ttl, negative_ttl, reserved;
    uint64_t cache_bytes;
    uint32_t ndots, dnssec; ///< tunix_dnssec_mode, formerly reserved zero.
};

/** On a sealed replacement, this header is followed immediately by server_count
 * tunix_dns_upstream records, route_count tunix_dns_suffix records, and
 * member_count uint32_t server indices, then https_bytes URL bytes in server
 * order. All three extension fields were reserved zero in classic policies.
 * Server groups with different privacy properties may not overlap.
 */
struct tunix_dns_policy_header {
    struct tunix_dns_options options;
    uint32_t server_count, route_count, member_count, https_bytes;
};

struct tunix_dns_upstream {
    struct tunix_dns_server scope;
    uint32_t family;
    uint32_t https_bytes; ///< NUL-terminated HTTPS URL length, or zero for ordinary DNS.
    uint8_t address6[16];
};

/** Consecutive member indices select an ordered subset by server ordinal.
 * An empty subset deliberately closes the scope. Names use canonical wire
 * labels, including the terminal root octet. */
struct tunix_dns_suffix {
    uint32_t name_bytes, flags, first_member, member_count;
    uint8_t name[TUNIX_RESOLVE_NAME_BYTES];
};

#ifdef __cplusplus
extern "C" {
#endif
/** Return a mandatory-CLOEXEC request FD, or -1/errno. Start reserves a handle;
 * DNS completion (including asynchronous resource/upstream failure) comes from
 * read. poll/select report readiness. Read one complete tunix_resolve_result,
 * or tunix_resolve_addresses_result for TU_RESOLVE_ADDRESSES. With PAGED,
 * read tunix_resolve_address_page or tunix_resolve_target_page records instead.
 * Each successful read commits
 * its page or legacy result. Reads after the last record return EOF. Failed
 * copyout preserves the current record.
 * Final close cancels this waiter without cancelling other shared lookups.
 * Provider loss fails the handle; it never selects a replacement service.
 */
int tunix_resolve_start(const struct tunix_resolve_query* query);
#ifdef __cplusplus
}
static_assert(sizeof(tunix_resolve_query) == 280);
static_assert(sizeof(tunix_resolve_result) == 2872);
static_assert(sizeof(tunix_resolve_addresses_result) == 1576);
static_assert(sizeof(tunix_resolve_address_page) == 1576);
static_assert(sizeof(tunix_resolve_target_page) == 2360);
static_assert(sizeof(tunix_dns_options) == 120);
static_assert(sizeof(tunix_dns_policy_header) == 136);
static_assert(sizeof(tunix_dns_upstream) == 48);
static_assert(sizeof(tunix_dns_suffix) == 272);
#endif
