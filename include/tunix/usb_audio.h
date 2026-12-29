// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

/** @file
 * Scoped USB AudioStreaming interface transport. Owned by usb-audio-drv.
 * USB descriptors select packet bounds and cadence. xHCI contexts, DMA and
 * addresses stay inside the kernel. All sample counts are USB service
 * intervals, unrelated to the number of frames in an audio-srv stream.
 */
#pragma once
#include <stdint.h>

/// tunix_service_scope() for the signed USB class driver. The descriptor
/// is image-bound. POLLIN signals an inventory change until the next scan.
#define TU_USB_AUDIO_SCOPE 0x20000000

/// Start at id=0, then pass the last id until ENOENT. Identities never wrap.
#define TU_USB_AUDIO_NEXT 0x54554101u
/// Read the selected configuration into data (bytes is capacity).
#define TU_USB_AUDIO_DESCRIBE 0x54554102u

struct tunix_usb_audio_device {
    uint64_t id, data;
    uint32_t bytes;
    uint16_t vendor, product;
    uint32_t intervals_per_second; ///< 1000 at full speed, 8000 at high speed.
    uint32_t window;               ///< Maximum service intervals outstanding on one pipe.
};

/// Claim this audio-only alternate and return a nonblocking descriptor.
/// The endpoint direction comes from its descriptor. Release by closing
/// the last reference. A second open before retirement can report EBUSY.
#define TU_USB_AUDIO_OPEN 0x54554103u

struct tunix_usb_audio_open {
    uint64_t id;
    uint8_t interface_number, alternate, endpoint, protocol;
    uint32_t frequency; ///< UAC1 programmable endpoint only. Zero for fixed rate.
    uint32_t packets;   ///< One batch in endpoint service intervals.
    uint32_t depth;     ///< Maximum batches outstanding, including completions.
};

/// Read a UAC2 clock source's current rate in Hz. Pure discovery, no SET_CUR.
#define TU_USB_AUDIO_RATE 0x54554104u

struct tunix_usb_audio_clock {
    uint64_t id;
    uint8_t control, clock;
    uint16_t reserved;
    uint32_t frequency;
};

/// Queue an OUT batch (packet lengths and packed data) or an IN batch
/// (no user data). Calls return -1 with errno on failure. No user pointer
/// survives a call. EAGAIN means no free credit for this descriptor yet.
#define TU_USB_AUDIO_QUEUE 0x54554105u
/// Reap in issue order. POLLIN signals completions, POLLHUP retires the
/// descriptor. For input supply space for every packet at maximum size.
/// Packet losses are reported separately and are never replayed.
#define TU_USB_AUDIO_REAP 0x54554106u

struct tunix_usb_audio_batch {
    uint64_t lengths; ///< uint16_t[packets] in host order.
    uint64_t data;    ///< Packed PCM, without inter-packet padding.
    uint32_t bytes;
    uint32_t losses;
    uint64_t completed_ns; ///< Monotonic timestamp of the final interval.
    uint64_t sequence;     ///< Driver cookie returned on completion.
};
