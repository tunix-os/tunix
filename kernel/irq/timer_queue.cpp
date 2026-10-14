#include <kernel/timer.hpp>

namespace kernel::timer {

// Every heap movement updates both timers' reverse indexes. Cancellation
// uses those indexes to remove an arbitrary timer without a linear search.
void Queue::swap(size_t a, size_t b) {
    auto* t = nodes_[a];
    nodes_[a] = nodes_[b];
    nodes_[b] = t;
    nodes_[a]->index = a;
    nodes_[b]->index = b;
}

// After insertion or replacement, only one heap direction can be invalid.
// Choose upward or downward repair from the parent comparison.
void Queue::repair(size_t i) {
    if (i && nodes_[i]->deadline < nodes_[(i - 1) / 2]->deadline) {
        while (i && nodes_[i]->deadline < nodes_[(i - 1) / 2]->deadline) {
            const auto parent = (i - 1) / 2;
            swap(i, parent);
            i = parent;
        }
    } else {
        while (2 * i + 1 < count_) {
            auto child = 2 * i + 1;
            if (child + 1 < count_ && nodes_[child + 1]->deadline < nodes_[child]->deadline)
                ++child;
            if (nodes_[i]->deadline <= nodes_[child]->deadline)
                break;
            swap(i, child);
            i = child;
        }
    }
}

bool Queue::insert(Timer& timer) {
    if (timer.index != SIZE_MAX || count_ == capacity)
        return false;
    timer.index = count_;
    nodes_[count_++] = &timer;
    repair(timer.index);
    return true;
}

// Move the last node into the gap, repair its position, then clear the
// removed timer's membership sentinel and the unused array slot.
bool Queue::remove(Timer& timer) {
    const auto index = timer.index;
    if (index >= count_ || nodes_[index] != &timer)
        return false;
    --count_;
    timer.index = SIZE_MAX;
    if (index != count_) {
        nodes_[index] = nodes_[count_];
        nodes_[index]->index = index;
        repair(index);
    }
    nodes_[count_] = nullptr;
    return true;
}
}
