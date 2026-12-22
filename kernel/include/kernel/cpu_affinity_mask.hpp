// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stdint.h>

namespace kernel::thread {
// The v1 scheduling/affinity interface represents one CPU per bit.
using CpuMask = uint64_t;
constexpr unsigned affinity_bits = sizeof(CpuMask) * 8;
}
