// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

namespace network::resolver {
/** Small replies stay inline. Larger RRsets share immutable backing across
 * cache, continuation and waiter snapshots. A builder detaches before editing. */
template <class T, unsigned Inline> class ResultList {
    struct alignas(alignof(T) > alignof(unsigned) ? alignof(T) : alignof(unsigned)) Block {
        unsigned refs, capacity;

        T* values() {
            return reinterpret_cast<T*>(this + 1);
        }
    };

    T small_[Inline]{};
    Block* block_{};
    unsigned count_{};

    T* values() {
        return block_ ? block_->values() : small_;
    }

    void release() {
        if (block_ && !__atomic_sub_fetch(&block_->refs, 1, __ATOMIC_ACQ_REL))
            free(block_);
    }

public:
    ResultList() = default;

    ResultList(const ResultList& source) {
        *this = source;
    }

    ResultList& operator=(const ResultList& source) {
        if (this != &source) {
            release();
            block_ = source.block_;
            count_ = source.count_;
            if (block_)
                __atomic_add_fetch(&block_->refs, 1u, __ATOMIC_RELAXED);
            else if (count_)
                memcpy(small_, source.small_, count_ * sizeof(T));
        }
        return *this;
    }

    ~ResultList() {
        release();
    }

    unsigned size() const {
        return count_;
    }

    size_t backing_bytes() const {
        return block_ ? sizeof(Block) + block_->capacity * sizeof(T) : 0;
    }

    const T& operator[](unsigned index) const {
        return (block_ ? block_->values() : small_)[index];
    }

    void clear() {
        release();
        block_ = nullptr;
        count_ = 0;
    }

    bool append(T entry) {
        if (count_ == UINT16_MAX)
            return false;
        const auto capacity = block_ ? block_->capacity : Inline;
        if (count_ == capacity ||
            (block_ && __atomic_load_n(&block_->refs, __ATOMIC_ACQUIRE) > 1)) {
            const auto grown = count_ < capacity ? capacity : capacity * 2;
            auto* replacement = static_cast<Block*>(malloc(sizeof(Block) + grown * sizeof(T)));
            if (!replacement)
                return false;
            *replacement = {1, grown};
            memcpy(replacement->values(), values(), count_ * sizeof(T));
            release();
            block_ = replacement;
        }
        values()[count_++] = entry;
        return true;
    }
};

struct ResultAddress {
    uint8_t bytes[16];
};

class AddressList : public ResultList<ResultAddress, 4> {
public:
    const uint8_t* operator[](unsigned index) const {
        return ResultList::operator[](index).bytes;
    }

    bool append(const uint8_t* address, unsigned bytes) {
        if (bytes != 4 && bytes != 16)
            return false;
        ResultAddress entry{};
        memcpy(entry.bytes, address, bytes);
        return ResultList::append(entry);
    }
};
}
