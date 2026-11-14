#pragma once
#include <stdlib.h>
#include <new>

namespace terminal_service {
/** Owner-confined, address-stable slots. Growth occurs only on ATTACH; steady
 * I/O scans initialized chunks without allocation. Kernel admission caps live
 * bindings independently of retained client virtual-address budgets. */
template <class T> class Clients {
    static constexpr unsigned chunk = 32, maximum = 2048;
    T initial_[chunk]{};
    T* chunks_[maximum / chunk]{initial_};
    unsigned size_ = chunk;

public:
    T* vacant() {
        for (unsigned i = 0; i < size_; ++i)
            if (!at(i).identity)
                return &at(i);
        if (size_ == maximum)
            return nullptr;
        auto* prepared = static_cast<T*>(malloc(chunk * sizeof(T)));
        if (!prepared)
            return nullptr;
        for (unsigned i = 0; i < chunk; ++i)
            new (prepared + i) T{};
        chunks_[size_ / chunk] = prepared;
        size_ += chunk;
        return prepared;
    }

    T& at(unsigned i) {
        return chunks_[i / chunk][i % chunk];
    }

    struct Iterator {
        Clients* owner;
        unsigned index;

        T& operator*() const {
            return owner->at(index);
        }

        Iterator& operator++() {
            ++index;
            return *this;
        }

        bool operator!=(const Iterator& other) const {
            return index != other.index;
        }
    };

    Iterator begin() {
        return {this, 0};
    }

    Iterator end() {
        return {this, size_};
    }
};
}
