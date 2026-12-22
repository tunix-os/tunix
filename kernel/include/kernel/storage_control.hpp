// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stdint.h>

namespace kernel::block {
struct Device;
}

namespace kernel::storage {
/** Boot-local partition-layout revision. All admitted table mutations advance
 * it before their first possible effect. Whole-device grants retain their fixed
 * extent authority; partition grants and mount scopes reject old revisions. */
uint64_t revision(const block::Device&);

/** Sleepable per-device administration gate. Serializes layout commit with the
 * final mount/open admission that establishes a retained backing lease. Mounted
 * filesystem IO never takes it. Acquire before partition-media admission; never
 * hold a namespace/table/spin lock while constructing this guard. */
class Administration {
public:
    explicit Administration(const block::Device&);
    ~Administration();
    Administration(const Administration&) = delete;
    Administration& operator=(const Administration&) = delete;
    bool held = false;
    bool advance(); ///< Owning guard only; false on exhaustion, never wraps.
private:
    unsigned index_;
};
}
