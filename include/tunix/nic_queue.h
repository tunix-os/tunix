// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

/** @file
 * Protected NIC queue enrollment. Only controlled network/NIC roles may use it.
 * Mapping identities are never authority without the matching scoped connection.
 */
#pragma once
#include <stdint.h>
#define TUNIX_NIC_QUEUE_VERSION 1u
/* Two 2-KiB packet slots fit a native backing page. The largest power of
 * two representable by v1's 16-bit advertised depth is 2^15. */
#define TU_NIC_QUEUE_MIN_ENTRIES 2u
#define TU_NIC_QUEUE_MAX_ENTRIES (1u << 15)
/* BUFFER_MAP returns its byte extent in the 32-bit entries field. */
#define TU_NIC_BUFFER_MAX_BYTES UINT32_MAX
#define TU_NIC_QUEUE_CREATE 1u
#define TU_NIC_QUEUE_ATTACH 2u
#define TU_NIC_QUEUE_RELEASE 3u
#define TU_NIC_BUFFER_MAP 4u

/** Versioned in/out record. CREATE inputs descriptor/direction/entries; ATTACH
 * inputs accepted descriptor/identity. Other CREATE/ATTACH output fields start
 * zero. RELEASE accepts a previous result. BUFFER_MAP maps an attenuated fixed
 * packet object, returning object identity, byte extent in entries, and mapping[0].
 * Stop/join local users before unmapping; release is not a TX completion proof.
 * @see [NIC ownership and retirement](nic.md)
 */
struct tunix_nic_queue {
    uint32_t version, size;     ///< Exact ABI version and sizeof this record.
    int32_t descriptor;         ///< CREATE: delegated NIC scope; ATTACH: accepted transport.
    uint32_t direction;         ///< 1 TX or 2 RX.
    uint32_t entries, reserved; ///< Power-of-two queue capacity; reserved is zero.
    uint64_t identity, driver;  ///< Nonrecycled bundle and exact driver incarnation.
    uint64_t mapping[6];        ///< SQ entries/producer/consumer, CQ entries/producer/consumer.
};
#ifdef __cplusplus
static_assert(sizeof(tunix_nic_queue) == 88);
extern "C" {
#endif
int tunix_nic_queue_control(unsigned operation, struct tunix_nic_queue*);
#ifdef __cplusplus
}
#endif
