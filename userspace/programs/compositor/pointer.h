// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once

#include <stdint.h>

enum { POINTER_SIZE = 12, POINTER_HOTSPOT = 1 };

/* U+2196 UP-LEFT ARROW with a one-pixel outline to stay visible over light
 * and dark surfaces. The tip at (1, 1) is the shared input hotspot.
 * Opaque grayscale is identical in Pixman ARGB and GL RGBA storage. */
#define W UINT32_C(0xfff2f2f2)
#define K UINT32_C(0xff000000)
static const uint32_t pointer_pixels[POINTER_SIZE * POINTER_SIZE] = {
    0, K, K, K, K, K, K, 0, 0, 0, 0, 0, K, W, W, W, W, W, W, K, 0, 0, 0, 0, K, W, W, W, K,
    K, K, 0, 0, 0, 0, 0, K, W, W, W, W, K, 0, 0, 0, 0, 0, 0, K, W, K, W, W, W, K, 0, 0, 0,
    0, 0, K, W, K, K, W, W, W, K, 0, 0, 0, 0, K, W, K, 0, K, W, W, W, K, 0, 0, 0, 0, K, 0,
    0, 0, K, W, W, W, K, 0, 0, 0, 0, 0, 0, 0, 0, K, W, W, W, K, 0, 0, 0, 0, 0, 0, 0, 0, K,
    W, W, W, K, 0, 0, 0, 0, 0, 0, 0, 0, K, W, W, K, 0, 0, 0, 0, 0, 0, 0, 0, 0, K, K, 0,
};
#undef K
#undef W
