// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once

namespace tunix::e1000 {
// One 4-KiB descriptor page per direction. Payloads live in separate,
// page-aligned DMA banks. The IOVA aperture contains only this device's arena.
inline constexpr unsigned descriptors = 256, buffer_bytes = 2048;
inline constexpr unsigned tx_table = 4096, rx_buffers = 8192;
inline constexpr unsigned tx_buffers = rx_buffers + descriptors * buffer_bytes;
inline constexpr unsigned arena_bytes = tx_buffers + descriptors * buffer_bytes;
inline constexpr unsigned iova = 4096;
}
