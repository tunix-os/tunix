// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/owned_array.hpp>
#include <kernel/poll.hpp>
#include <kernel/thread.hpp>
#include <kernel/virtual_memory.hpp>
#include <tunix/usb_audio.h>

namespace kernel::usb::audio {
/// The transport is boot-owned and outlives all open interface descriptions.
struct Worker {
    thread::WaitQueue* task;
    uint64_t* sequence;
    void kick() const;
};

struct Batch {
    uint64_t cookie{}, time{};
    unsigned lost{};
};

/** One driver -> controller -> driver cycle per batch. The driver-side
 * ioctls serialize private cursors. A submitted batch cannot be rewritten
 * until the matching completion has been reaped. Even an interrupted user
 * copy pins its CPU storage through the open file, independently of DMA.
 */
struct Stream {
    unsigned references = 1;
    uint64_t process{}, image{};
    Worker worker{};
    tunix_usb_audio_open request{};
    bool closed{}, disconnected{};
    thread::Mutex client;
    ipc::PollSource events;
    memory::PageAllocation memory; ///< First page holds the TRB ring.
    OwnedArray<Batch> batches;
    OwnedArray<uint16_t> lengths;
    unsigned stride{}, maximum{};
    uint64_t submitted{}, completed{}, reaped{};

    uint8_t* packet(unsigned index) const {
        return static_cast<uint8_t*>(memory.base) + 4096 + size_t(index) * stride;
    }

    bool input() const {
        return request.endpoint & 128;
    }

    void disconnect();
    void release();
};

/// Slow-path work in the owning controller thread. Admission and completion
/// hold separate references so cancellation never retires controller work.
struct Request {
    Request* next{};
    unsigned references = 1;
    tunix_usb_audio_clock clock{};
    tunix_usb_audio_open open{};
    Stream* stream{};
    thread::WaitQueue done;
    long error{};
    bool completed{}, abandoned{};
    void finish(long result);
    void release();
};

struct Device {
    Device* next{};
    tunix_usb_audio_device description{};
    OwnedArray<uint8_t> configuration;
    Worker worker{};
    Request *head{}, *tail{};
    unsigned references = 1;

    /// Serialize with registry removal. Only the controller thread consumes.
    Request* take();
    void release();
};

/// Controller-owned registration. Withdraw before closing any active streams.
void publish(Device&);
void withdraw(Device&);
/// Return a CLOEXEC, nontransferable bus FD for the signed class driver.
long directory();
} // namespace kernel::usb::audio
