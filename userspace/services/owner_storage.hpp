#pragma once
#include <stdlib.h>
#include <new>

namespace service {
/** Bounded owner-thread storage. Growth occurs only during copied admission;
 * data processing and retirement allocate nothing. References stay stable until
 * the owner joins and destroys the whole ledger. No cross-thread publication. */
template <class T, unsigned Chunk, unsigned Maximum> class OwnerStorage {
    static_assert(Chunk && Maximum % Chunk == 0);
    T initial_[Chunk]{};
    T* segments_[Maximum / Chunk]{initial_};
    unsigned size_ = Chunk;

public:
    OwnerStorage() = default;
    OwnerStorage(const OwnerStorage&) = delete;
    OwnerStorage& operator=(const OwnerStorage&) = delete;

    ~OwnerStorage() {
        for (unsigned i = 1; i < size_ / Chunk; ++i) {
            for (unsigned j = 0; j < Chunk; ++j)
                segments_[i][j].~T();
            free(segments_[i]);
        }
    }

    T* grow() {
        if (size_ == Maximum)
            return nullptr;
        auto* segment = static_cast<T*>(malloc(sizeof(T) * Chunk));
        if (!segment)
            return nullptr;
        for (unsigned i = 0; i < Chunk; ++i)
            new (segment + i) T{};
        segments_[size_ / Chunk] = segment;
        size_ += Chunk;
        return segment;
    }

    /// Owner-only indexed traversal; references stay stable through segment growth.
    unsigned size() const {
        return size_;
    }

    T& operator[](unsigned i) {
        return segments_[i / Chunk][i % Chunk];
    }

    struct Iterator {
        OwnerStorage* owner;
        unsigned index;

        T& operator*() const {
            return owner->segments_[index / Chunk][index % Chunk];
        }

        Iterator& operator++() {
            ++index;
            return *this;
        }

        bool operator!=(const Iterator& other) const {
            return index != other.index;
        }
    };

    struct ConstIterator {
        const OwnerStorage* owner;
        unsigned index;

        const T& operator*() const {
            return owner->segments_[index / Chunk][index % Chunk];
        }

        ConstIterator& operator++() {
            ++index;
            return *this;
        }

        bool operator!=(const ConstIterator& other) const {
            return index != other.index;
        }
    };

    ConstIterator begin() const {
        return {this, 0};
    }

    ConstIterator end() const {
        return {this, size_};
    }

    Iterator begin() {
        return {this, 0};
    }

    Iterator end() {
        return {this, size_};
    }
};
}
