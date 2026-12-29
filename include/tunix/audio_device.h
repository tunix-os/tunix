// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <tunix/device.h>

/** Operating grant, ACTIVE only. All returned addresses are offsets in the
 * grant, never physical addresses. The provider contract defines the payload.
 * VirtIO Sound returns four u16 depths in argument and four u16 doorbell byte
 * offsets in sequence, in control/event/TX/RX order (low lane first).
 * bytes = PCM streams. mapping[0] = jacks, mapping[1] = channel maps.
 */
#define TUNIX_DEVICE_AUDIO_INFO 16u
/** Setup/teardown only. Defined by the provider contract. No steady-state
 * buffer or position updates require a control call. HDA INFO returns GCAP
 * in argument and the discovered codec address bitmap in sequence. */
#define TUNIX_DEVICE_AUDIO_CONTROL 17u
