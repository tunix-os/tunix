// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <tunix/device_manager.h>

namespace device_policy {
struct Rule;

/// All-or-nothing replacement. Matching is pure and never opens a device.
/// Rules and snapshots are indexed by discovery IDs, not by PCI slot order.
class Rules {
public:
    Rules() = default;
    ~Rules();
    Rules(const Rules&) = delete;
    Rules& operator=(const Rules&) = delete;
    void swap(Rules&);

    /// Load trusted package and administrator directories relative to a pinned
    /// root. Missing directories are empty. A failed load leaves this set intact.
    bool load(int root);
    /// Evaluate a single record against a complete, ID-sorted tree.
    tunix_device_rule evaluate(const tunix_device_list&, const tunix_device_record&) const;

private:
    Rule* rules_ = nullptr;
    size_t count_ = 0, capacity_ = 0;
    bool parse(char* line);
    bool read_file(int dir, const char* name);
};
}
