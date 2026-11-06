#pragma once
#include <kernel/heap.hpp>
#include <stdint.h>

namespace kernel::vfs {
/** Bounded transient copy buffer. Ordinary reads can carry a 64-KiB backend
 * run without enlarging kernel stacks. Allocation pressure falls back to one
 * stack page; no cache/backing lifetime escapes the enclosing operation. */
class ReadBuffer {
public:
    explicit ReadBuffer(size_t requested) {
        if (requested > sizeof(small_)) {
            size_ = requested < 65536 ? requested : 65536;
            allocated_ = static_cast<uint8_t*>(memory::allocate(size_));
            if (!allocated_)
                size_ = sizeof(small_);
        }
    }

    ~ReadBuffer() {
        memory::deallocate(allocated_);
    }

    ReadBuffer(const ReadBuffer&) = delete;
    ReadBuffer& operator=(const ReadBuffer&) = delete;

    uint8_t* data() {
        return allocated_ ? allocated_ : small_;
    }

    size_t size() const {
        return size_;
    }

private:
    uint8_t small_[4096];
    uint8_t* allocated_ = nullptr;
    size_t size_ = sizeof(small_);
};
}
