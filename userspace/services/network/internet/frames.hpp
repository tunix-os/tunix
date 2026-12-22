// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <new>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>

namespace network::internet {
/** Copy-owned Ethernet output. The consumer must finish reading a frame before
 * popping it. Blocks grow with queued frames and return to the allocator after
 * drain, independent of the configured admission limit. */
class Frames {
public:
    static constexpr size_t default_limit = 1000;

    struct Frame {
        size_t size;
        uint8_t bytes[1514];
    };

private:
    static constexpr size_t block_frames = 16;

    struct Block {
        Block* next;
        Frame frames[block_frames];
    };

    const size_t& limit_;
    Block initial_;
    Block *head_ = &initial_, *tail_ = &initial_, *spare_{};
    size_t read_{}, write_{}, count_{};

public:
    explicit Frames(const size_t& limit) : limit_(limit) {
        initial_.next = nullptr;
    }

    Frames(const Frames&) = delete;
    Frames& operator=(const Frames&) = delete;

    ~Frames() {
        clear();
    }

    Frame* push() {
        if (count_ >= limit_)
            return nullptr;
        if (write_ == block_frames) {
            auto* next = spare_;
            if (!next) {
                auto* memory = malloc(sizeof(Block));
                if (!memory)
                    return nullptr;
                next = new (memory) Block;
            }
            spare_ = nullptr;
            next->next = nullptr;
            tail_->next = next;
            tail_ = next;
            write_ = 0;
        }
        auto* frame = &tail_->frames[write_++];
        frame->size = 0;
        ++count_;
        return frame;
    }

    const Frame* front() const {
        return count_ ? &head_->frames[read_] : nullptr;
    }

    void pop() {
        if (!count_)
            return;
        if (!--count_) {
            if (head_ == &initial_)
                read_ = write_ = 0;
            else
                clear();
            return;
        }
        if (++read_ != block_frames)
            return;
        auto* drained = head_;
        head_ = drained->next;
        read_ = 0;
        if (drained != &initial_) {
            if (!spare_)
                spare_ = drained;
            else
                free(drained);
        }
    }

    void clear() {
        while (head_) {
            auto* block = head_;
            head_ = block->next;
            if (block != &initial_)
                free(block);
        }
        if (spare_)
            free(spare_);
        spare_ = nullptr;
        initial_.next = nullptr;
        head_ = tail_ = &initial_;
        read_ = write_ = count_ = 0;
    }
};
}
