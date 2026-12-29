// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

/** @file
 * Sequenced-packet discovery and admission for audio-srv. Every successful
 * open/export returns two fixed-size shared objects in producer, consumer order.
 * Each peer receives write access to exactly one object. The producer object
 * also holds the PCM ring. A hung up control endpoint ends the stream.
 */
#pragma once
#include <tunix/audio.h>
#define TU_ROLE_AUDIO 14u
#define TU_ROLE_AUDIO_DRIVER 15u
#define TU_ROLE_USB_AUDIO_DRIVER 16u
#define TUNIX_SERVICE_PEER_AUDIO 64u
#define TU_AUDIO_SCOPE (-5)
#define TU_AUDIO_SEAT_SCOPE (-6)
/// tunix_service_scope() flag for signed drivers. Returns a CLOEXEC lookup
/// descriptor for the current mixer, bound to the caller's process and image.
#define TU_AUDIO_DRIVER_SCOPE 0x10000000
#define TUNIX_SERVICE_PEER_AUDIO_SEAT 128u
#define TUNIX_SERVICE_PEER_AUDIO_REVIEW 256u
#define TUNIX_SERVICE_PEER_AUDIO_PLAY_ONLY 512u
#define TU_AUDIO_PROTOCOL 1u
#define TU_AUDIO_UNITY 1000000u
#define TU_AUDIO_SERVICE "audio"

enum tunix_audio_operation {
    TU_AUDIO_NEXT = 1,
    TU_AUDIO_OPEN,
    TU_AUDIO_EXPORT,
    TU_AUDIO_SET_VOLUME,
    TU_AUDIO_SET_DEFAULT,
    TU_AUDIO_SET_MUTE,
    TU_AUDIO_STATS,
    TU_AUDIO_REVIEW,
    TU_AUDIO_REVOKE_CAPTURE,
    TU_AUDIO_WATCH,
    TU_AUDIO_GAIN_UP,
    TU_AUDIO_GAIN_DOWN,
    TU_AUDIO_FLIP_MUTE
};

/** Private, seat-bound conversation with the active compositor. Serial
 * refers to a pending open on this provider only. No client-supplied strings
 * enter a prompt. Closing the conversation retires outstanding approvals.
 * The reviewer may also send a one-way tunix_audio_request with just
 * GAIN_UP, GAIN_DOWN or FLIP_MUTE for the current playback default. */
struct tunix_audio_review {
    uint64_t serial, endpoint;
    int32_t pid;
    uint32_t approved;
};

struct tunix_audio_request {
    uint32_t version, operation;
    struct tunix_audio_config config;
    uint64_t value;
};

struct tunix_audio_metrics {
    uint64_t cycles, frames, late, underruns, overruns;
    uint64_t max_late_ns, max_busy_ns, busy_ns;
    uint64_t driver_xruns, driver_position, driver_time_ns;
    uint32_t streams, target;
};

struct tunix_audio_reply {
    uint32_t version, error;
    struct tunix_audio_device device;
    struct tunix_audio_metrics metrics;
};
#ifdef __cplusplus
static_assert(sizeof(tunix_audio_request) == 128);
static_assert(sizeof(tunix_audio_device) == 152);
static_assert(sizeof(tunix_audio_reply) == 256);
#endif
