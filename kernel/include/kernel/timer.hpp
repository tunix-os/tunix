#pragma once
#include <kernel/deferred.hpp>
#include <stdint.h>

namespace kernel::timer {

// Timer state has three distinct memberships: heap index, deferred queue,
// and callback execution. Reclamation must quiesce all three on the owner CPU.
struct Timer {
    using Callback = void (*)(void*);

    constexpr explicit Timer(Callback fn, void* arg = nullptr)
        : callback(fn), context(arg), work(deliver, this) {}

    Timer(const Timer&) = delete;
    Timer& operator=(const Timer&) = delete;
    uint64_t deadline = 0;
    uint64_t period = 0;

    // SIZE_MAX means absent from the heap; it does not imply the callback
    // is absent from the deferred queue or finished executing.
    size_t index = SIZE_MAX;
    bool queued = false, running = false;
    bool cancelled = false;
    uint32_t owner = UINT32_MAX;
    Callback callback;
    void* context;
    irq::DeferredWork work;
    static void deliver(void* pointer);
};

// CPU-affine timers. Cancellation removes both heap and deferred membership;
// a running callback cannot be synchronously cancelled by itself.
bool arm(Timer& timer, uint64_t absolute_ns, uint64_t period_ns = 0);
// False means the consumer has claimed/is executing the callback: cancellation
// is requested but the object is not quiescent. Retry from process context.
bool cancel(Timer& timer);
void initialize_local();
void refresh(); // Owner CPU, IF clear; recompute timer/quantum/maintenance minimum.
bool self_test();

// Allocation-free indexed min-heap, caller supplies local interrupt exclusion.
class Queue {
public:
    static constexpr size_t capacity = 128;
    bool insert(Timer& timer);
    bool remove(Timer& timer);

    Timer* first() const {
        return count_ ? nodes_[0] : nullptr;
    }

    size_t size() const {
        return count_;
    }

private:
    Timer* nodes_[capacity]{};
    size_t count_ = 0;
    void swap(size_t a, size_t b);
    void repair(size_t index);
};
}
