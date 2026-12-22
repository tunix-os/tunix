// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <tunix/input_ring.h>
#include <tunix/input_service.h>
#include <errno.h>
#include <string.h>

namespace input {
struct Link {
    const tunix_input_ring_control* control = nullptr;
    tunix_input_ring_producer* producer = nullptr;
    tunix_input_ring_consumer* consumer = nullptr;

#if TUNIX_SCHED_WAKE_PROFILE
    uint64_t trace_id = 0;
#endif

    bool connect() {
        if (control && __atomic_load_n(&control->identity, __ATOMIC_ACQUIRE))
            return true;
        control = nullptr;
        producer = nullptr;
        consumer = nullptr;
        tunix_input_ring_attachment attachment{};
        if (tunix_input_service(TU_INPUT_CONNECT, &attachment))
            return false;
        control = reinterpret_cast<const tunix_input_ring_control*>(attachment.control);
        producer = reinterpret_cast<tunix_input_ring_producer*>(attachment.producer);
        consumer = reinterpret_cast<tunix_input_ring_consumer*>(attachment.consumer);
        return true;
    }

    bool open() const {
        return control && __atomic_load_n(&control->open, __ATOMIC_ACQUIRE);
    }

    void notify_owner() {
        // Pair the owner's arm-then-rescan with publication before testing armed.
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        if (__atomic_load_n(&consumer->owner_armed, __ATOMIC_ACQUIRE))
            tunix_input_service(TU_INPUT_KICK_TERMINAL, nullptr);
    }

    bool emit(const uint8_t* bytes, size_t size, uint32_t kind = TU_INPUT_TEXT) {
        if (!open() || size > 8)
            return false;
        const auto tail = __atomic_load_n(&producer->tail, __ATOMIC_RELAXED);
        const auto head = __atomic_load_n(&consumer->head, __ATOMIC_ACQUIRE);
        if (tail - head >= TU_INPUT_RING_CAPACITY) {
            lost();
            return false;
        }
        auto& record = producer->records[tail % TU_INPUT_RING_CAPACITY];
        record = {};
        record.kind = kind;
        record.bytes = size;
        memcpy(record.data, bytes, size);
#if TUNIX_SCHED_WAKE_PROFILE
        producer->trace_ids[tail % TU_INPUT_RING_CAPACITY] = trace_id;
        if (trace_id)
            tunix_input_service(TU_INPUT_TRACE_PUBLISH, reinterpret_cast<void*>(trace_id));
#endif
        __atomic_store_n(&producer->tail, tail + 1, __ATOMIC_RELEASE);
        notify_owner();
        return true;
    }

    void lost() {
        if (open()) {
            __atomic_add_fetch(&producer->lost, 1u, __ATOMIC_RELEASE);
            notify_owner();
        }
    }
};
}
