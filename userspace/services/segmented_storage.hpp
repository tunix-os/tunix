#pragma once
#include <stdlib.h>
#include <new>

namespace service {
/** Stable, bounded metadata segments protected by an external index lock.
 * Prepare/discard outside that lock; publish and access under it. Published
 * backing remains until every reader/owner joins. Unlike OwnerStorage this
 * helper supports admission shared by multiple owner threads. */
template<class T, unsigned Chunk, unsigned Maximum> class SegmentedStorage {
    static_assert(Chunk && Maximum >= Chunk && Maximum % Chunk == 0);
    T initial_[Chunk]{};
    T* segments_[Maximum / Chunk]{initial_};
    unsigned size_ = Chunk;

public:
    SegmentedStorage() = default;
    SegmentedStorage(const SegmentedStorage&) = delete;
    SegmentedStorage& operator=(const SegmentedStorage&) = delete;
    ~SegmentedStorage() {
        for (unsigned i = 1; i < Maximum / Chunk; ++i) discard(segments_[i]);
    }

    unsigned size() const { return size_; }
    bool full() const { return size_ == Maximum; }
    T& operator[](unsigned i) { return segments_[i / Chunk][i % Chunk]; }

    static T* prepare() {
        auto* memory = static_cast<T*>(malloc(sizeof(T) * Chunk));
        if (memory)
            for (unsigned i = 0; i < Chunk; ++i) new (memory + i) T{};
        return memory;
    }

    static void discard(T* memory) {
        if (!memory) return;
        for (unsigned i = 0; i < Chunk; ++i) memory[i].~T();
        free(memory);
    }

    bool publish(T* memory) {
        if (!memory || full()) return false;
        segments_[size_ / Chunk] = memory;
        size_ += Chunk;
        return true;
    }

    struct Iterator {
        SegmentedStorage* storage;
        unsigned index;
        T& operator*() const { return (*storage)[index]; }
        Iterator& operator++() { ++index; return *this; }
        bool operator!=(const Iterator& other) const { return index != other.index; }
    };
    Iterator begin() { return {this, 0}; }
    Iterator end() { return {this, size_}; }
};
}
