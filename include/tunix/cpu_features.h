// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stdint.h>
/* Native startup metadata, independent of Linux AT_HWCAP encodings.
 * Bits describe usable instructions on every admitted CPU, not CPUID alone. */
#define TU_AT_CPU_FEATURES_V1 0x54550004UL
#define TU_AT_STATIC_IFUNC_V1 0x54550005UL
#define TU_CPU_AVX2 (1ULL << 0)
#define TU_CPU_AVX512 (1ULL << 1) /* F, BW and VL plus enabled extended state */
#define TU_CPU_ERMS (1ULL << 2)
#define TU_CPU_FSRM (1ULL << 3)
#define TU_CPU_X86_64_V4 (1ULL << 4) /* Full psABI v4, including DQ and CD */
#ifdef __cplusplus
extern "C" {
#endif
extern uint64_t __tunix_cpu_features;
#ifdef __cplusplus
}
#endif
