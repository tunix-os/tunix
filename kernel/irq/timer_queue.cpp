#include <kernel/timer.hpp>
namespace kernel::timer {
void Queue::swap(size_t a, size_t b) {
    auto* t = nodes_[a]; nodes_[a] = nodes_[b]; nodes_[b] = t;
    nodes_[a]->index = a; nodes_[b]->index = b;
}
void Queue::repair(size_t i) {
    if (i && nodes_[i]->deadline < nodes_[(i - 1) / 2]->deadline) {
        while (i && nodes_[i]->deadline < nodes_[(i - 1) / 2]->deadline) {
            const auto parent = (i - 1) / 2; swap(i, parent); i = parent;
        }
    } else {
        while (2 * i + 1 < count_) {
            auto child = 2 * i + 1;
            if (child + 1 < count_ && nodes_[child + 1]->deadline < nodes_[child]->deadline) ++child;
            if (nodes_[i]->deadline <= nodes_[child]->deadline) break;
            swap(i, child); i = child;
        }
    }
}
bool Queue::insert(Timer& timer) {
    if (timer.index != SIZE_MAX || count_ == capacity) return false;
    timer.index = count_; nodes_[count_++] = &timer; repair(timer.index); return true;
}
bool Queue::remove(Timer& timer) {
    const auto index = timer.index;
    if (index >= count_ || nodes_[index] != &timer) return false;
    --count_; timer.index = SIZE_MAX;
    if (index != count_) { nodes_[index] = nodes_[count_]; nodes_[index]->index = index; repair(index); }
    nodes_[count_] = nullptr; return true;
}
}
