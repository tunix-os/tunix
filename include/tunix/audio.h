// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

/** @file
 * Native PCM streams. All positions and sizes count interleaved frames, times
 * use CLOCK_MONOTONIC nanoseconds. A stream has one logical caller. Serialize
 * access including close, and open a fresh stream after fork or exec.
 * Functions return 0 or -1 with errno unless a different result is specified.
 */
#pragma once
#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

enum tunix_audio_direction { TU_AUDIO_PLAYBACK = 1, TU_AUDIO_CAPTURE = 2 };
/** Little-endian packed samples. Float full scale is -1..1. */
enum tunix_audio_encoding {
    TU_AUDIO_U8 = 1, TU_AUDIO_S16, TU_AUDIO_S24, TU_AUDIO_S32, TU_AUDIO_F32, TU_AUDIO_F64,
    TU_AUDIO_S24_32 ///< Signed low 24 bits in four bytes.
};

/// Channel bits follow WAVEFORMATEXTENSIBLE speaker order. Zero means device order.
struct tunix_audio_format {
    uint32_t rate, channels, encoding, channel_mask;
};

/** Stable only within the named provider generation. All zeros select the
 * current default. TU_AUDIO_LOOPBACK selects the caller's private test bus.
 */
struct tunix_audio_endpoint {
    uint64_t provider, id;
};
#define TU_AUDIO_LOOPBACK UINT64_MAX

/** Playback fed by an independent clock. Prime half the ring and pace writes
 * from that clock. Leave clear for ordinary demand-driven playback. */
#define TU_AUDIO_ASYNC 1u
struct tunix_audio_config {
    struct tunix_audio_endpoint endpoint;
    struct tunix_audio_format format;
    uint32_t direction;
    uint32_t period, capacity; ///< Requested wake interval and ring size. Zero asks for defaults.
    uint32_t flags; ///< TU_AUDIO_ASYNC, or zero.
    char name[64]; ///< Descriptive NUL-terminated label, never used for admission.
};

#define TU_AUDIO_DEFAULT 1u
#define TU_AUDIO_VIRTUAL 2u
#define TU_AUDIO_MUTED 4u
#define TU_AUDIO_RUNNING 8u
/** Point-in-time endpoint description. Native format and timing describe
 * the driver side. Applications may request a different rate and sample type.
 */
struct tunix_audio_device {
    struct tunix_audio_endpoint endpoint;
    struct tunix_audio_format format;
    uint32_t direction, period, capacity, flags;
    uint32_t volume; ///< Linear amplitude in parts per million. 1000000 is unity.
    uint32_t reserved;
    char name[96];
};

struct tunix_audio_status {
    uint64_t position; ///< Client frames retired (playback) or produced (capture).
    uint64_t timestamp_ns; ///< Time associated with position, zero until started.
    uint64_t xruns; ///< Count of underrun or overrun episodes.
    uint64_t discontinuities; ///< Clock restarts and explicit flushes.
    uint32_t available; ///< Frames writable for playback, readable for capture.
    uint32_t delay; ///< Estimated queueing and conversion delay in stream frames.
    int32_t rate_adjust_ppm; ///< Clock trim. Positive consumes source frames faster.
    uint32_t reserved;
};

enum tunix_audio_setting {
    TU_AUDIO_VOLUME = 1, ///< Linear gain in parts per million, 0..1000000.
    TU_AUDIO_MUTE, ///< Boolean.
    TU_AUDIO_DEFAULT_ROUTE, ///< Route future opens to this endpoint.
    TU_AUDIO_STOP_RECORDINGS ///< Revoke all recording streams of this login.
};

struct tunix_audio_stream;
/// Snapshot a specific endpoint, or the default in the requested direction.
int tunix_audio_get_device(struct tunix_audio_endpoint endpoint, uint32_t direction,
                           struct tunix_audio_device* device);
/// Change one setting under local seat policy. Mutations are never retried.
int tunix_audio_set(struct tunix_audio_endpoint endpoint, uint32_t direction,
                    uint32_t setting, uint32_t value);
/// Enumerate the next device in id order. Start with *after={0,0}. ENOENT at end.
int tunix_audio_next(struct tunix_audio_endpoint* after, struct tunix_audio_device* result);
/// Open a stopped stream. On success config receives the negotiated geometry.
int tunix_audio_open(struct tunix_audio_config* config, struct tunix_audio_stream** result);
/// Abandon outstanding frames and release mappings. Does not drain.
void tunix_audio_close(struct tunix_audio_stream* stream);
/// Start or resume processing. Playback can be primed before start.
int tunix_audio_start(struct tunix_audio_stream* stream);
/// Stop processing at the next period boundary and retain queued data.
int tunix_audio_pause(struct tunix_audio_stream* stream);
/// Discard queued data and stop. Cannot retract frames already passed to hardware.
int tunix_audio_flush(struct tunix_audio_stream* stream);
/// Process queued playback, then stop at the mix boundary. UINT64_MAX waits indefinitely.
int tunix_audio_drain(struct tunix_audio_stream* stream, uint64_t deadline_ns);
/// Read a coherent observation. No control round trip.
int tunix_audio_query(struct tunix_audio_stream* stream, struct tunix_audio_status* status);
/** Opt into descriptor readiness for POSIX event loops. Returns a borrowed
 * descriptor for POLLIN and hangup, or -1. Never read, write or close it.
 * Check availability after waking and call again to rearm stale readiness.
 * Pass zero to disable. Native clients should use tunix_audio_wait().
 */
int tunix_audio_poll_fd(struct tunix_audio_stream* stream, uint32_t minimum);
/// Wait for at least minimum frames, loss of peer, or an absolute deadline.
int tunix_audio_wait(struct tunix_audio_stream* stream, uint32_t minimum, uint64_t deadline_ns);
/** Borrow up to *frames contiguous frames. EAGAIN if empty/full. Only one
 * loan at a time. Commit fewer (including zero) to release the unused tail.
 * A capture pointer is read-only. Never retain a pointer after commit or close.
 */
int tunix_audio_begin(struct tunix_audio_stream* stream, void** data, uint32_t* frames);
int tunix_audio_commit(struct tunix_audio_stream* stream, uint32_t frames);
/// Adjust this stream's software gain. Range 0..1000000.
int tunix_audio_volume(struct tunix_audio_stream* stream, uint32_t gain);
/// Return the interleaved frame size in bytes, or zero for an invalid format.
uint32_t tunix_audio_frame_bytes(const struct tunix_audio_format* format);
#ifdef __cplusplus
}
#endif
