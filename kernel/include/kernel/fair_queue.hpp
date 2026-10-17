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
    FairNode* left = nullptr;
    FairNode* right = nullptr;
    unsigned height = 1;
    int64_t minimum_runtime = 0;

    bool queued() const {
        return owner_ != nullptr;
    }

private:
    friend class FairQueue;
    const FairQueue* owner_ = nullptr;
};

// Augmented AVL: earliest (deadline, identity) among runtime <= eligibility.
// Current and delayed sleepers need separate accounting, not selectable nodes.
// This container is not yet connected to Tunix's runtime scheduler.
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
    // Rare O(n) common-coordinate translation. Ordering/augmentation survive;
    // reject overflow before changing any node. Caller serializes all readers.
    bool translate(int64_t offset);

    size_t count() const {
        return count_;
    }

    const FairNode* root() const {
        return root_;
    }

private:
    FairNode* root_ = nullptr;
    size_t count_ = 0;
};
}
