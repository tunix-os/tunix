// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stdint.h>

namespace kernel::ipc::queue_limits {
// Defaults and privileged ceilings from Linux's POSIX mqueue policy.
inline constexpr unsigned queues = 256;
inline constexpr unsigned messages = 10;
inline constexpr unsigned payload = 8192;
inline constexpr unsigned hard_messages = 65536;
inline constexpr unsigned hard_payload = 16 * 1024 * 1024;
inline constexpr unsigned priorities = 32768;
inline constexpr uint64_t uid_bytes = 819200;
}

namespace kernel::ipc {
inline constexpr unsigned sysv_id_ceiling = 1u << 15; // Linux default IPCMNI mode.
}

namespace kernel::ipc::sysv_message_limits {
inline constexpr unsigned queues = 32000;
inline constexpr unsigned queue_ceiling = sysv_id_ceiling;
inline constexpr unsigned payload = 8192;
inline constexpr unsigned queue_bytes = 16384;
}

namespace kernel::ipc::sysv_semaphore_limits {
inline constexpr unsigned sets = 32000;
inline constexpr unsigned per_set = 32000;
inline constexpr unsigned total = sets * per_set;
inline constexpr unsigned operations = 500;
inline constexpr int value = 32767;
}

namespace kernel::ipc::sysv_shared_limits {
inline constexpr unsigned segments = 4096;
inline constexpr uint64_t size = UINT64_MAX - (1ull << 24);
inline constexpr uint64_t pages = size;
}
