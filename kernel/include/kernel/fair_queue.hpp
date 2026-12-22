// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stdint.h>
#include <stddef.h>

namespace kernel::sched {
class FairQueue;

// Intrusive ordering only; the caller owns lifetime, synchronization and fair
// accounting. Drain before destroying nodes or the queue. Keys may change only
// while detached. Virtual coordinates must
// be rebased by the accounting layer before overflow; comparison never wraps.
struct FairNode {
    FairNode() = default;
    FairNode(const FairNode&) = delete;
    FairNode& operator=(const FairNode&) = delete;

    int64_t deadline = 0, runtime = 0;
    uint64_t identity = 0;
    bool group = false; // Workload and thread IDs are issued by distinct registries.

    bool tie_before(const FairNode& other) const {
        return identity == other.identity ? group < other.group : identity < other.identity;
    }

    FairNode* left = nullptr;
    FairNode* right = nullptr;
    unsigned height = 1;
    __int128 absolute_runtime = 0, absolute_deadline = 0, minimum_runtime = 0;
    __int128 minimum_coordinate = 0, maximum_coordinate = 0;
    int64_t runtime_value() const;
    int64_t deadline_value() const;
    int64_t minimum_value() const;

    bool queued() const {
        return owner_ != nullptr;
    }

private:
    friend class FairQueue;
    const FairQueue* owner_ = nullptr;
};

// Augmented AVL: earliest (deadline, identity) among runtime <= eligibility.
// Current and delayed sleepers need separate accounting, not selectable nodes.
// Coordinates translate through a queue epoch without visiting members.
class FairQueue {
public:
    FairQueue() = default;
    FairQueue(const FairQueue&) = delete;
    FairQueue& operator=(const FairQueue&) = delete;

    bool insert(FairNode& node);
    bool remove(FairNode& node);
    FairNode* eligible(int64_t limit, size_t* visited = nullptr) const;
    // Minimum runtime among keys strictly earlier than boundary. Useful to
    // derive an eligibility event without scanning every queued competitor.
    bool runtime_before(const FairNode& boundary, int64_t& out, size_t* visited = nullptr) const;
    // Constant-time common-coordinate translation using cached extrema.
    // Reject overflow before changing the epoch. Caller serializes readers.
    bool translate(int64_t offset);

    size_t count() const {
        return count_;
    }

    const FairNode* root() const {
        return root_;
    }

private:
    friend struct FairNode;
    __int128 origin_ = 0;
    FairNode* root_ = nullptr;
    size_t count_ = 0;
};
}
