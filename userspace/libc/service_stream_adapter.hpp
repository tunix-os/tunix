// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include "service_dispatch.hpp"
#include <tunix/service_io.h>
#include <tunix/checked_copy.h>
#include "wait_internal.hpp"

namespace tunix::dispatch {
enum class Counter { requests, completed, waits, copy_faults, read_deliveries, read_cancellations };

/// Shared mechanics for reviewed sequenced stream protocols, not a universal RPC
/// format. Wire owns operation numbers/page types and optional instrumentation.
/// Libc never accepts executable callbacks or pointers from the peer's response.
template <class Wire> struct StreamAdapter {
    static bool opened(const tunix_service_control_page* control) {
        return __atomic_load_n(&control->open, __ATOMIC_ACQUIRE) != 0;
    }

    /// Wait for this response sequence while the binding remains open.
    /// A wakeup alone cannot establish completion. Recheck both conditions
    /// after a kernel wait, just as on the shared-memory fast path.
    static bool await(tunix_service_control_page* control, const typename Wire::Response* response,
                      uint32_t sequence) {
        constexpr unsigned attempts = [] {
            if constexpr (requires { Wire::spin_count; })
                return Wire::spin_count;
            else
                return 128u;
        }();
        for (unsigned spin = 0; spin < attempts && opened(control) &&
                                __atomic_load_n(&response->sequence, __ATOMIC_ACQUIRE) != sequence;
             ++spin) {
            if constexpr (requires { response->owner_armed; })
                if (__atomic_load_n(&response->owner_armed, __ATOMIC_ACQUIRE))
                    break;
            tunix::sync::brief_wait(const_cast<uint32_t*>(&response->sequence),
                                    __atomic_load_n(&response->sequence, __ATOMIC_ACQUIRE));
        }
        if (opened(control) && __atomic_load_n(&response->sequence, __ATOMIC_ACQUIRE) != sequence) {
            tunix_service_binding wait{1,
                                       sizeof(tunix_service_binding),
                                       Wire::interface,
                                       0,
                                       -1,
                                       0,
                                       control->identity,
                                       0,
                                       sequence,
                                       0};
            Wire::count(Counter::waits);
            if (tunix_service_binding_control(TU_BINDING_WAIT, &wait))
                return false;
        }
        return opened(control) &&
               __atomic_load_n(&response->sequence, __ATOMIC_ACQUIRE) == sequence;
    }

    // A loadable adapter requests its own protocol. Built-ins instead receive
    // an already selected binding from the descriptor dispatcher.
    static void* enroll(unsigned fd) {
        tunix_service_binding message{
            1, sizeof(tunix_service_binding), Wire::interface, 0, int32_t(fd), 0, 0, 0, 0, 0};
        if (tunix_service_binding_control(TU_BINDING_ENROLL, &message))
            return nullptr;
        auto* control = reinterpret_cast<tunix_service_control_page*>(message.control);
        activate(control);
        return control;
    }

    static void activate(void* address) {
        auto* control = static_cast<tunix_service_control_page*>(address);
        if constexpr (requires(typename Wire::Request& page) { page.wake_capable; }) {
            if (opened(control)) {
                auto* request = reinterpret_cast<typename Wire::Request*>(control->request_address);
                if (request)
                    __atomic_store_n(&request->wake_capable, 1u, __ATOMIC_RELEASE);
            }
        }
    }

    static Result write(void* binding, const void* source, size_t bytes) {
        auto* control = static_cast<tunix_service_control_page*>(binding);
        if (!control || !(control->rights & TU_RIGHT_WRITE))
            return {};
        auto* request = reinterpret_cast<typename Wire::Request*>(control->request_address);
        auto* response =
            reinterpret_cast<const typename Wire::Response*>(control->response_address);
        if (!request || !response || !opened(control))
            return {}; // Closed fork/retirement pages contain only zeroes.
        uint32_t expected = 0;
        if (!__atomic_compare_exchange_n(&request->busy, &expected, 1u, false, __ATOMIC_ACQUIRE,
                                         __ATOMIC_RELAXED))
            return {}; // Never wait for a writer interrupted by this signal handler.
        size_t done = 0;
        while (done < bytes) {
            auto sequence = __atomic_load_n(&request->sequence, __ATOMIC_ACQUIRE);
            if (sequence == UINT32_MAX) {
                __atomic_store_n(&request->busy, 0u, __ATOMIC_RELEASE);
                if (!done)
                    return {};
                break;
            }
            const auto size = bytes - done < Wire::transfer ? bytes - done : size_t(Wire::transfer);
            if (tunix_copy_checked(request->data, static_cast<const uint8_t*>(source) + done,
                                   size)) {
                Wire::count(Counter::copy_faults);
                __atomic_store_n(&request->busy, 0u, __ATOMIC_RELEASE);
                if (done) {
                    return Result::completed(long(done));
                }
                return Result::completed(-EFAULT);
            }
            if (!opened(control)) {
                return Result::unknown();
            }
            request->operation = Wire::write;
            request->size = unsigned(size);
            __atomic_store_n(&request->sequence, ++sequence, __ATOMIC_RELEASE);
            Wire::count(Counter::requests);
            if (!await(control, response, sequence)) {
                // A published timeout is uncertain. Poison this credit: no replay,
                // no reuse, and no fake short result hiding the risk.
                return Result::unknown();
            }
            const auto returned = response->result;
            if (!opened(control) ||
                __atomic_load_n(&response->sequence, __ATOMIC_ACQUIRE) != sequence ||
                returned < -4095 || returned > long(size)) {
                return Result::unknown();
            }
            Wire::count(Counter::completed);
            if (returned == -EAGAIN && !done) {
                __atomic_store_n(&request->busy, 0u, __ATOMIC_RELEASE);
                return {State::rejected_without_effects, 0};
            }
            if (returned <= 0) {
                __atomic_store_n(&request->busy, 0u, __ATOMIC_RELEASE);
                return Result::completed(done ? long(done) : returned);
            }
            done += size_t(returned);
            if (returned < long(size))
                break;
        }
        __atomic_store_n(&request->busy, 0u, __ATOMIC_RELEASE);
        return Result::completed(long(done));
    }

    static Result read(void* binding, void* destination, size_t bytes) {
        auto* control = static_cast<tunix_service_control_page*>(binding);
        if (!control || !(control->rights & TU_RIGHT_READ))
            return {};
        const auto flags = control->flags;
        auto* request = reinterpret_cast<typename Wire::Request*>(control->request_address);
        auto* response =
            reinterpret_cast<const typename Wire::Response*>(control->response_address);
        if (!request || !response || !opened(control))
            return {};
        uint32_t expected = 0;
        if (!__atomic_compare_exchange_n(&request->busy, &expected, 1u, false, __ATOMIC_ACQUIRE,
                                         __ATOMIC_RELAXED))
            return {};
        auto sequence = __atomic_load_n(&request->sequence, __ATOMIC_ACQUIRE);
        if (sequence > UINT32_MAX - 2) {
            __atomic_store_n(&request->busy, 0u, __ATOMIC_RELEASE);
            return {};
        }
        const auto size = bytes < Wire::transfer ? bytes : size_t(Wire::transfer);
        request->operation = Wire::read;
        request->size = unsigned(size);
        __atomic_store_n(&request->sequence, ++sequence, __ATOMIC_RELEASE);
        Wire::count(Counter::requests);
        if (!await(control, response, sequence)) {
            return Result::unknown();
        }
        const auto returned = response->result;
        const auto token = response->token;
        const auto idle = response->argument;
        if (!opened(control) || __atomic_load_n(&response->sequence, __ATOMIC_ACQUIRE) != sequence)
            return Result::unknown();
        if (returned == -EAGAIN) {
            // Empty/busy input waits remain interruptible in the mediated path.
            Wire::count(Counter::completed);
            __atomic_store_n(&request->busy, 0u, __ATOMIC_RELEASE);
            return {State::rejected_without_effects, 0};
        }
        if (returned < 0 || returned > long(size) || !token || idle > 1 ||
            response->size != unsigned(returned)) {
            return Result::unknown();
        }
        Wire::count(Counter::completed);
        Wire::count(Counter::read_deliveries);
        const bool copied = !tunix_copy_checked(destination, response->data, size_t(returned));
        if (!copied)
            Wire::count(Counter::copy_faults);
        // Retirement replaces pages in place. Only a still-open control proves
        // that the completed copy used the original response throughout.
        if (!opened(control)) {
            return Result::unknown();
        }
        request->operation = Wire::ack;
        request->size = 0;
        request->token = token;
        request->argument = copied;
        __atomic_store_n(&request->sequence, ++sequence, __ATOMIC_RELEASE);
        Wire::count(Counter::requests);
        const bool acknowledged = await(control, response, sequence);
        const bool accepted = acknowledged && response->result == 0;
        if (acknowledged) {
            Wire::count(Counter::completed);
            __atomic_store_n(&request->busy, 0u, __ATOMIC_RELEASE);
        }
        // Already copied bytes are never replayed because an ACK was lost. An
        // expired/withdrawn exposed snapshot is consumed by the service. Conversely,
        // EFAULT promises preservation only after a confirmed cancellation.
        if (!copied) {
            if (accepted)
                Wire::count(Counter::read_cancellations);
            return accepted ? Result::completed(-EFAULT) : Result::unknown();
        }
        if (!returned && idle && (flags & TU_O_NONBLOCK))
            return Result::completed(-EAGAIN);
        return Result::completed(returned);
    }
};
}
