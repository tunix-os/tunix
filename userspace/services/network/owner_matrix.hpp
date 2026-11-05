#pragma once
#include "owner_queue.hpp"
#include <new>
#include <stdlib.h>

namespace network::runtime {

/** Startup-owned private SPSC lane matrix, sized to the active worker count.
 * Rows belong to producers and columns to consumers. Creation precedes thread
 * publication; destruction requires joined producers/consumers and drained pins.
 * The 16-worker ceiling bounds allocation and queue-credit accounting. There is
 * no resize operation and no allocation on packet publication or consumption.
 */
template <class T, size_t Capacity> class OwnerMatrix {
    using Queue = OwnerQueue<T, Capacity>;
    Queue* lanes_{};
    unsigned count_{};

public:
    OwnerMatrix() = default;
    OwnerMatrix(const OwnerMatrix&) = delete;
    OwnerMatrix& operator=(const OwnerMatrix&) = delete;

    bool initialize(unsigned count) {
        if (lanes_ || !count || count > 16)
            return false;
        void* storage = nullptr;
        if (posix_memalign(&storage, alignof(Queue), sizeof(Queue) * count * count))
            return false;
        lanes_ = static_cast<Queue*>(storage);
        count_ = count;
        for (unsigned i = 0; i < count * count; ++i)
            new (&lanes_[i]) Queue;
        return true;
    }

    Queue* operator[](unsigned producer) {
        return lanes_ + producer * count_;
    }

    ~OwnerMatrix() {
        for (unsigned i = 0; i < count_ * count_; ++i)
            lanes_[i].~Queue();
        free(lanes_);
    }
};

}
