// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stddef.h>

namespace tunix::hid {
// USB HID parser bounds used by Linux. The report bit budget leaves one byte
// for an optional report ID. Endpoint packet size is separate transport data.
inline constexpr size_t descriptor_bytes = 4096;
inline constexpr size_t report_bytes = 16384;
inline constexpr unsigned report_bits = (report_bytes - 1) * 8;
inline constexpr unsigned item_bits = 256;
inline constexpr unsigned item_count = 12288;
inline constexpr unsigned global_stack = 4;
}
