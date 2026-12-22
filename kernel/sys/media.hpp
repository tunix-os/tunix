// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stdint.h>

namespace kernel::vfs {
struct File;
}

namespace kernel::user {
struct Process;

/// A consumed, broker-authorized operation. No descriptor or name is retained
/// in the proof. The mount owner rechecks the cut immediately before editing.
struct MediaAccess {
    uint64_t id = 0, attachment = 0;
    uint64_t seat = 0, process = 0, image = 0, login = 0, space = 0;
    uint64_t broker = 0, broker_image = 0;
    int32_t broker_pid = 0;
    uint32_t uid = 0, flags = 0;
};

/// Thread context. Caller pins an IOCTL descriptor. Exactly one claim may succeed.
long claim_media(Process&, vfs::File&, MediaAccess&);
bool current_media_access(Process&, const MediaAccess&);
}
