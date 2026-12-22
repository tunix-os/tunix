// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stdint.h>
#include <stddef.h>

namespace kernel::sched {
// Absolute coordinates are epoch-relative only at the API boundary. The epoch
// bound leaves room for a million maximum-weight members in signed 128-bit sums.
struct FairAggregate {
    __int128 sum = 0;
    uint64_t weight = 0;
    size_t count = 0;
    __int128 minimum = __int128(1) << 120;
    __int128 maximum = -(__int128(1) << 120);
};

struct FairLedgerNode {
    FairLedgerNode *left = nullptr, *right = nullptr, *parent = nullptr;
    __int128 runtime = 0, deadline = 0;
    uint32_t weight = 0;
    unsigned height = 1;
    bool active = true, delayed = false, cleared = false;
    FairAggregate ready, debt;
};

// Intrusive AVL with lazy cancellation of delayed service debt. No node is
// reclaimed by a bulk clear; its owner removes it on wake/retirement. Parent
// links let an owning task observe a pending clear without pushing a subtree.
class FairLedger {
public:
    void insert(FairLedgerNode& node);
    void remove(FairLedgerNode& node);
    void prune(size_t* visited = nullptr);
    static bool active(const FairLedgerNode& node);
    FairAggregate total() const;

    FairAggregate delayed() const {
        return root_ ? root_->debt : FairAggregate{};
    }

private:
    FairLedgerNode* root_ = nullptr;
};
}
