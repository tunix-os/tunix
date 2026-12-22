// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/task_resources.hpp>
#include <kernel/vfs.hpp>
#include <tunix/inotify.h>

namespace kernel::vfs::inotify {
using Header = tunix_inotify_event;
static_assert(sizeof(Header) == 16);

/** Packed FIFO. The instance mutex serializes publication and head reservations.
 * A reserved prefix stays immutable during an unlocked checked copy. Writers
 * can still append to that chunk. The emergency record never needs allocation. */
struct Queue {
    struct Chunk {
        explicit Chunk(void* storage) : data(static_cast<uint8_t*>(storage)) {}

        Chunk* next = nullptr;
        uint8_t* const data;
        unsigned begin = 0, end = 0, last = 0;
        task_resource::Ticket charge;

        Header at(unsigned offset) {
            Header h;
            __builtin_memcpy(&h, data + offset, sizeof(h));
            return h;
        }
    };

    Queue();
    ~Queue();
    Queue(const Queue&) = delete;
    /// Caller owns gate. Copy one name immediately or report loss on this instance.
    void push(int wd, uint32_t mask, uint32_t cookie = 0, const char* name = nullptr);
    /// Copy whole events to the caller. Returns bytes or a negative errno.
    /// Enter without gate. Transfer callbacks can fault or block.
    long read(File&, Transfer&, size_t);
    /// Last descriptor closed. Wake readers still holding operation pins.
    void close();
    /// Snapshot for poll, select and epoll. Another reader can win the race.
    unsigned ready() const;

    /// Unread bytes including padded names. Used by FIONREAD.
    size_t size() const {
        return __atomic_load_n(&bytes, __ATOMIC_ACQUIRE);
    }

    thread::Mutex gate;     ///< Protects both watch indices and the queue.
    ipc::PollSource events; ///< Notified on readable transitions and last close.

private:
    Chunk* new_chunk();
    void append(Chunk&);
    void overflow();
    void consume(unsigned length, unsigned count);
    void publish(unsigned span);
    void wake();

    const unsigned limit; ///< New instances snapshot max_queued_events.
    unsigned records = 0;
    size_t bytes = 0;
    Chunk* head = nullptr;
    Chunk* tail = nullptr;
    Chunk* spare = nullptr; ///< Reuse one drained chunk across bursts, return all others.
    Header overflow_record{-1, TU_IN_Q_OVERFLOW, 0, 0};
    Chunk emergency{&overflow_record};
    bool overflowing = false;
    unsigned reserved_end = 0; ///< Byte offset in head, zero when no reader owns a prefix.
    bool contended = false;    ///< Another reader hit a reserved prefix and may need rearming.
    uint64_t sequence = 0;
    thread::WaitQueue changed;
};
}
