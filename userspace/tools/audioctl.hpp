// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <tunix/audio.h>

/// Validate PCM WAVE headers and stream samples through native audio leases.
int wave_command(bool record, tunix_audio_endpoint endpoint, const char* path, uint32_t seconds);

/// Report a command failure on standard error and return a failing status.
int audio_error(const char* operation);
/// Print diagnostic counters for a single endpoint or the directional default.
int audio_stats(tunix_audio_endpoint endpoint, uint32_t direction);

#if TUNIX_AUDIO_TEST
/// Disposable VM tests. Never linked into a normal interactive image.
int audio_qualify(const char* method);
#endif
