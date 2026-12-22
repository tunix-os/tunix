// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include "growing_owner_queue.hpp"
#include <new>
#include <stdlib.h>

namespace network::runtime {

/** Sparse SPSC owner lanes. The producer alone creates each row's branches
 * and queues. Consumers acquire published addresses and never allocate.
 * Joined peers are required before destroying any part of the matrix. */
template <class T, size_t Capacity> class OwnerMatrix {
    using Queue = GrowingOwnerQueue<T, Capacity>;
    static constexpr unsigned radix = 64;

    struct Leaf {
        Queue* peers[radix];
    };

    struct Branch {
        Leaf* leaves[radix];
    };

    // A 16-bit owner number uses 4 top bits and two 6-bit indexes.
    struct Row {
        Branch* branches[16];
    };

    Row* rows_ = nullptr;
    ByteBudget* budget_ = nullptr;

    template <class Node, class... Args>
    static Node* find(Node*& address, bool create, Args&&... args) {
        auto* node = __atomic_load_n(&address, __ATOMIC_ACQUIRE);
        if (node || !create)
            return node;
        // Only the source of this row can reach the creation branch.
        void* storage = nullptr;
        constexpr auto alignment = alignof(Node) < sizeof(void*) ? sizeof(void*) : alignof(Node);
        if (posix_memalign(&storage, alignment, sizeof(Node)))
            return nullptr;
        node = new (storage) Node{static_cast<Args&&>(args)...};
        __atomic_store_n(&address, node, __ATOMIC_RELEASE);
        return node;
    }

    Queue* lookup(unsigned from, unsigned to, bool create) {
        auto* branch = find(rows_[from].branches[to >> 12], create);
        if (!branch)
            return nullptr;
        auto* leaf = find(branch->leaves[(to >> 6) & (radix - 1)], create);
        return leaf ? find(leaf->peers[to & (radix - 1)], create, *budget_) : nullptr;
    }

public:
    static constexpr unsigned maximum_owners = 1u << 16;
    static constexpr size_t inline_records = Queue::inline_records;

    OwnerMatrix() = default;
    OwnerMatrix(const OwnerMatrix&) = delete;
    OwnerMatrix& operator=(const OwnerMatrix&) = delete;

    bool initialize(unsigned count, ByteBudget& budget) {
        if (rows_ || !count || count > maximum_owners)
            return false;
        rows_ = static_cast<Row*>(calloc(count, sizeof(Row)));
        count_ = rows_ ? count : 0;
        budget_ = &budget;
        return rows_;
    }

    Queue* producer(unsigned from, unsigned to) {
        return lookup(from, to, true);
    }

    struct Position {
        OwnerMatrix& matrix;
        unsigned from, to;

        bool push(T& item) {
            auto* queue = matrix.producer(from, to);
            return queue && queue->push(item);
        }

        bool pop(T& item) {
            auto* queue = matrix.lookup(from, to, false);
            return queue && queue->pop(item);
        }

        bool available() {
            auto* queue = matrix.lookup(from, to, false);
            return !queue || queue->available();
        }

        bool empty() {
            auto* queue = matrix.lookup(from, to, false);
            return !queue || queue->empty();
        }

        void close() {
            if (auto* queue = matrix.lookup(from, to, false))
                queue->close();
        }

        bool drained() {
            auto* queue = matrix.lookup(from, to, false);
            return !queue || queue->drained();
        }
#if TUNIX_NETWORK_BENCHMARK
        typename Queue::Statistics statistics() {
            auto* queue = matrix.lookup(from, to, false);
            return queue ? queue->statistics() : typename Queue::Statistics{};
        }
#endif
    };

    struct Source {
        OwnerMatrix& matrix;
        unsigned from;

        Position operator[](unsigned to) {
            return {matrix, from, to};
        }
    };

    Source operator[](unsigned from) {
        return {*this, from};
    }

    ~OwnerMatrix() {
        for (unsigned i = 0; i < count_; ++i)
            for (auto* branch : rows_[i].branches) {
                if (!branch)
                    continue;
                for (auto* leaf : branch->leaves) {
                    if (!leaf)
                        continue;
                    for (auto* queue : leaf->peers)
                        if (queue) {
                            queue->~Queue();
                            free(queue);
                        }
                    free(leaf);
                }
                free(branch);
            }
        free(rows_);
    }

private:
    unsigned count_ = 0;
};

}
