#pragma once
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

namespace network::resolver {
/** Small replies stay inline. Larger RRsets share immutable backing across
 * cache, continuation and waiter snapshots. A builder detaches before editing. */
class AddressList {
    struct Address { uint8_t bytes[16]; };
    struct Block {
        unsigned refs, capacity;
        Address* values() { return reinterpret_cast<Address*>(this + 1); }
    };
    static constexpr unsigned inline_count = 4;
    Address small_[inline_count]{};
    Block* block_{};
    unsigned count_{};

    Address* values() { return block_ ? block_->values() : small_; }

    void release() {
        if (block_ && !__atomic_sub_fetch(&block_->refs, 1, __ATOMIC_ACQ_REL))
            free(block_);
    }

public:
    AddressList() = default;
    AddressList(const AddressList& source) { *this = source; }
    AddressList& operator=(const AddressList& source) {
        if (this != &source) {
            release();
            block_ = source.block_;
            count_ = source.count_;
            if (block_)
                __atomic_add_fetch(&block_->refs, 1u, __ATOMIC_RELAXED);
            else if (count_)
                memcpy(small_, source.small_, count_ * sizeof(Address));
        }
        return *this;
    }
    ~AddressList() { release(); }

    unsigned size() const { return count_; }
    size_t backing_bytes() const {
        return block_ ? sizeof(Block) + block_->capacity * sizeof(Address) : 0;
    }
    const uint8_t* operator[](unsigned index) const {
        return (block_ ? block_->values() : small_)[index].bytes;
    }

    void clear() {
        release();
        block_ = nullptr;
        count_ = 0;
    }

    bool append(const uint8_t* address, unsigned bytes) {
        if ((bytes != 4 && bytes != 16) || count_ == UINT16_MAX)
            return false;
        Address entry{};
        memcpy(entry.bytes, address, bytes);
        const auto capacity = block_ ? block_->capacity : inline_count;
        if (count_ == capacity ||
            (block_ && __atomic_load_n(&block_->refs, __ATOMIC_ACQUIRE) > 1)) {
            const auto grown = count_ < capacity ? capacity : capacity * 2;
            auto* replacement = static_cast<Block*>(malloc(sizeof(Block) + grown * sizeof(Address)));
            if (!replacement)
                return false;
            *replacement = {1, grown};
            memcpy(replacement->values(), values(), count_ * sizeof(Address));
            release();
            block_ = replacement;
        }
        values()[count_++] = entry;
        return true;
    }
};
}
