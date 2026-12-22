// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include "session.hpp"
#include <tunix/display_pool.h>

namespace tunix::display::virtio {
/** One authenticated session owns this output. Per-source storage has a
 * stable address until shutdown. The index grows on enrollment only. */
template <class Driver> class SourcePool {
    struct Source {
        SessionFront front;
        EventPage released;
        LaneEvent release;
        alignas(PresentationLane) unsigned char lane_storage[sizeof(PresentationLane)];
        PresentationLane* lane{};
        uint64_t sequence{}, token{};
    };

    Driver& driver_;
    const tunix_display_open& open_;
    SurfaceArena& arena_;
    pthread_mutex_t& queue_;
    int fd_;
    uint64_t iova_;
    Source** slots_{};
    size_t count_{}, capacity_{};
    Source* active_{};
    Output output_;
    Lease draw_{output_, render}, submit_{output_, present};

    void retire(Source& source) {
        if (source.lane)
            source.lane->~PresentationLane();
        source.front.retire(driver_, arena_, queue_);
        source.~Source();
        free(&source);
    }

    int grow(uint64_t index, Source*& source) {
        if (index != count_)
            return EINVAL;
        if (count_ == capacity_) {
            if (capacity_ > SIZE_MAX / sizeof(*slots_) / 2)
                return EOVERFLOW;
            const size_t capacity = capacity_ ? capacity_ * 2 : 1;
            auto* next = static_cast<Source**>(realloc(slots_, capacity * sizeof(*slots_)));
            if (!next)
                return ENOMEM;
            slots_ = next;
            capacity_ = capacity;
        }
        void* storage = malloc(sizeof(Source));
        if (!storage)
            return ENOMEM;
        source = new (storage) Source{};
        auto& front = source->front;
        int error =
            front.prepare(driver_, fd_, arena_, queue_, iova_, {1, open_.width, open_.height},
                          open_.command_pages, TUNIX_TEST_RETAIN_FRONT);
        if (!error && !source->released.create(true))
            error = ENOMEM;
        if (!error) {
            source->lane = new (source->lane_storage)
                PresentationLane(submit_, draw_, front.mode, front.resource, front.pixels());
        }
        if (error) {
            retire(*source);
            return error;
        }
        using service::DirectionalState;
        static_assert(sizeof(DirectionalState) == TU_DISPLAY_POOL_EVENT_BYTES);
        const auto end = front.surface.address + front.extent.bytes;
        source->release.bind(
            static_cast<DirectionalState*>(source->released.mapping),
            reinterpret_cast<const DirectionalState*>(end - sizeof(DirectionalState)));
        front.capacity = (front.extent.bytes - front.extent.command_offset -
                          sizeof(DirectionalState) - sizeof(PresentationSlot)) /
                         sizeof(Damage);
        slots_[count_++] = source;
        return 0;
    }

public:
    SourcePool(Driver& driver, const tunix_display_open& open, SurfaceArena& arena,
               pthread_mutex_t& queue, int fd, uint64_t iova)
        : driver_(driver), open_(open), arena_(arena), queue_(queue), fd_(fd), iova_(iova) {}

    ~SourcePool() {
        if (active_) {
            QueueLock lock(queue_);
            if (!driver_.execute(set_scanout(open_.connector, {}, 0, driver_.fence())))
                _exit(1);
        }
        // Disabling scanout above retired any source held until displacement.
        while (count_)
            retire(*slots_[--count_]);
        free(slots_);
    }

    void run() {
        EventPage requests, acknowledgments;
        if (!requests.create(false) || !acknowledgments.create(true)) {
            refuse_open(fd_, ENOMEM);
            return;
        }
        const auto incarnation = open_.provider;
        const int events[] = {requests.fd, acknowledgments.fd};
        for (int event : events)
            if (::service::control::send(fd_, &incarnation, sizeof(incarnation), event) !=
                sizeof(incarnation))
                return;
        LaneEvent group;
        group.bind(static_cast<service::DirectionalState*>(acknowledgments.mapping),
                   static_cast<const service::DirectionalState*>(requests.mapping));
        const auto* selected = reinterpret_cast<const uint64_t*>(uintptr_t(requests.mapping) +
                                                                 TU_DISPLAY_POOL_INDEX_OFFSET);
        for (uint64_t sequence = 1; sequence;) {
            bool control = false;
            if (!group.await(sequence, fd_, UINT64_MAX, &control)) {
                tunix_display_pool_request request;
                if (!control ||
                    recv(fd_, &request, sizeof(request), MSG_TRUNC) != sizeof(request) ||
                    request.version != TU_DISPLAY_POOL_SESSION)
                    break;
                Source* source{};
                if (int error = grow(request.index, source))
                    refuse_open(fd_, error);
                else if (!source->front.send_offer(fd_, TU_DISPLAY_LINEAR_SESSION,
                                                   source->released.fd))
                    break;
                continue;
            }
            const auto index = __atomic_load_n(selected, __ATOMIC_ACQUIRE);
            if (index >= count_)
                break;
            Source& source = *slots_[index];
            Source* previous = active_;
            if (TUNIX_TEST_RETAIN_FRONT && previous == &source)
                break;
            auto& front = source.front;
            const auto* slot = front.slot();
            uint64_t token{};
            Result result{};
            {
                QueueLock lock(queue_);
                const auto outcome = source.lane->present(
                    driver_, *slot, reinterpret_cast<const Damage*>(slot + 1), front.capacity,
                    front.scratch, front.capacity, ++source.sequence, token, result,
                    active_ == &source ? nullptr : &open_.connector);
                if (outcome == PresentationLane::Outcome::device_uncertain)
                    _exit(1);
                if (outcome != PresentationLane::Outcome::completed)
                    break;
                active_ = &source;
            }
            // Virtio uploads finish reading guest pixels at the device fence.
            source.token = token;
            Source* released = TUNIX_TEST_RETAIN_FRONT ? previous : &source;
            if (released &&
                (!released->lane->collected(released->token) || released->release.publish()))
                break;
            if (group.publish())
                break;
            ++sequence;
        }
    }
};
}
