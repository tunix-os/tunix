// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

/** @file
 * Mixer subscriptions for desktop clients. Use tunix_audio_next() and
 * tunix_audio_get_device() for authoritative, generation-tagged snapshots.
 */
#pragma once
#include <tunix/audio.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Relative operations for tunix_audio_set(). These serialize with sliders
 * and shortcuts on the provider. Clients need no read-modify-write loop. */
enum tunix_audio_relative_setting {
    TU_AUDIO_RAISE = 5,  ///< Atomic relative increase in parts per million, clipped to unity.
    TU_AUDIO_LOWER,      ///< Atomic relative decrease in parts per million, clipped to zero.
    TU_AUDIO_TOGGLE_MUTE ///< Toggle mute. Pass zero as the value.
};

/** Subscribe before reading the initial snapshot. Returns a nonblocking,
 * close-on-exec descriptor for POLLIN, or -1 with errno. Only an active
 * physical login or a system process may observe recording activity.
 * Close the descriptor to unsubscribe. Reconnect after seat or provider loss.
 */
int tunix_audio_watch(void);
/// Drain coalescible invalidations. Returns 1 if dirty, 0 if clean, -1 on loss.
int tunix_audio_changed(int descriptor);

#ifdef __cplusplus
}
#endif
