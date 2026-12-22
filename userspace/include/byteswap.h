// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stdint.h>

/* Inline functions evaluate arguments once, including expressions with side effects. */
static inline uint16_t bswap_16(uint16_t value) { return __builtin_bswap16(value); }
static inline uint32_t bswap_32(uint32_t value) { return __builtin_bswap32(value); }
static inline uint64_t bswap_64(uint64_t value) { return __builtin_bswap64(value); }
