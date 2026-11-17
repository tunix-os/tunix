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

    bool emit(const uint8_t* bytes, size_t size, uint32_t kind = TU_INPUT_TEXT) {
        if (!open() || size > 8)
            return false;
        const auto tail = __atomic_load_n(&producer->tail, __ATOMIC_RELAXED);
        const auto head = __atomic_load_n(&consumer->head, __ATOMIC_ACQUIRE);
        if (tail - head >= TU_INPUT_RING_CAPACITY) {
            __atomic_add_fetch(&producer->lost, 1u, __ATOMIC_RELEASE);
            return false;
        }
        auto& record = producer->records[tail % TU_INPUT_RING_CAPACITY];
        record = {};
        record.kind = kind;
        record.bytes = size;
        memcpy(record.data, bytes, size);
        __atomic_store_n(&producer->tail, tail + 1, __ATOMIC_RELEASE);
        return true;
    }

    void lost() {
        if (open())
            __atomic_add_fetch(&producer->lost, 1u, __ATOMIC_RELEASE);
    }
};
}
