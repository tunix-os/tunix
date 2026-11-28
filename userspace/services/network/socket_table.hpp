#pragma once
#include <new>
#include <stdint.h>
#include <stdlib.h>

namespace network::socket {

/** Owner-local endpoint index. Grow only on socket admission. Rehashing
 * relocates bucket heads, while live socket state and offers stay in place. */
template <class Socket, uint64_t Socket::* Identity = nullptr> class SocketTable {
    Socket** buckets_{};
    size_t bucket_count_{}, count_{};
    Socket* first_{};

    static uint64_t& identity(Socket& socket) {
        if constexpr (Identity != nullptr)
            return socket.*Identity;
        else
            return socket.binding.endpoint;
    }

    static size_t bucket(uint64_t id, size_t count) {
        // Endpoint IDs encode the owner in their low bits.
        id ^= id >> 33;
        id *= 0xff51afd7ed558ccdull;
        id ^= id >> 33;
        return id & (count - 1);
    }

    bool grow() {
        if (bucket_count_ > SIZE_MAX / (2 * sizeof(Socket*)))
            return false;
        const size_t count = bucket_count_ ? bucket_count_ * 2 : 16;
        auto** buckets = static_cast<Socket**>(calloc(count, sizeof(Socket*)));
        if (!buckets)
            return false;
        for (auto* socket = first_; socket; socket = socket->next) {
            auto*& head = buckets[bucket(identity(*socket), count)];
            socket->hash_next = head;
            head = socket;
        }
        free(buckets_);
        buckets_ = buckets;
        bucket_count_ = count;
        return true;
    }

public:
    SocketTable() = default;
    SocketTable(const SocketTable&) = delete;
    SocketTable& operator=(const SocketTable&) = delete;
    ~SocketTable() { free(buckets_); } // The enclosing protocol retires all sockets first.

    Socket* first() const { return first_; }

    struct Iterator {
        Socket* socket;
        Socket& operator*() const { return *socket; }
        void operator++() { socket = socket->next; }
        bool operator!=(Iterator other) const { return socket != other.socket; }
    };

    Iterator begin() const { return {first_}; }
    Iterator end() const { return {nullptr}; }

    Socket* find(uint64_t id) const {
        if (!id || !bucket_count_)
            return nullptr;
        for (auto* socket = buckets_[bucket(id, bucket_count_)]; socket; socket = socket->hash_next)
            if (identity(*socket) == id)
                return socket;
        return nullptr;
    }

    Socket* create(uint64_t id) {
        if (!id || (count_ == bucket_count_ && !grow()))
            return nullptr;
        auto* backing = malloc(sizeof(Socket));
        if (!backing)
            return nullptr;
        auto* socket = new (backing) Socket{};
        identity(*socket) = id;
        auto*& head = buckets_[bucket(id, bucket_count_)];
        socket->hash_next = head;
        head = socket;
        socket->next = first_;
        if (first_)
            first_->previous = socket;
        first_ = socket;
        ++count_;
        return socket;
    }

    void remove(Socket& socket) {
        auto** link = &buckets_[bucket(identity(socket), bucket_count_)];
        while (*link != &socket)
            link = &(*link)->hash_next;
        *link = socket.hash_next;
        if (socket.next)
            socket.next->previous = socket.previous;
        if (socket.previous)
            socket.previous->next = socket.next;
        else
            first_ = socket.next;
        socket.~Socket();
        free(&socket);
        if (!--count_) {
            free(buckets_);
            buckets_ = nullptr;
            bucket_count_ = 0;
        }
    }
};
}
