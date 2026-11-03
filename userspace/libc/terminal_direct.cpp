#include "service_dispatch.hpp"
#include <tunix/terminal_direct.h>
#include <tunix/checked_copy.h>
#include "wait_internal.hpp"

namespace {
using tunix::dispatch::Result;
using tunix::dispatch::State;
#if TUNIX_SELF_TESTS
__thread tunix_terminal_direct_stats statistics;
#define COUNT(field) __atomic_fetch_add(&statistics.field, uint64_t(1), __ATOMIC_RELAXED)
#else
#define COUNT(field) ((void)0)
#endif

bool opened(const tunix_terminal_control_page* control) {
    return __atomic_load_n(&control->open, __ATOMIC_ACQUIRE) != 0;
}

bool await(tunix_terminal_control_page* control, const tunix_terminal_response_page* response,
           uint32_t sequence) {
    for (unsigned spin = 0; spin < 128 && opened(control) &&
                            __atomic_load_n(&response->sequence, __ATOMIC_ACQUIRE) != sequence;
         ++spin)
        tunix::sync::brief_wait(const_cast<uint32_t*>(&response->sequence),
                                __atomic_load_n(&response->sequence, __ATOMIC_ACQUIRE));
    if (opened(control) && __atomic_load_n(&response->sequence, __ATOMIC_ACQUIRE) != sequence) {
        tunix_service_binding wait{1,
                                   sizeof(tunix_service_binding),
                                   TU_INTERFACE_TERMINAL,
                                   0,
                                   -1,
                                   0,
                                   control->identity,
                                   0,
                                   sequence,
                                   0};
        COUNT(waits);
        if (tunix_service_binding_control(TU_BINDING_WAIT, &wait))
            return false;
    }
    return opened(control) && __atomic_load_n(&response->sequence, __ATOMIC_ACQUIRE) == sequence;
}

void* enroll(unsigned fd) {
    tunix_service_binding message{
        1, sizeof(tunix_service_binding), TU_INTERFACE_TERMINAL, 0, int32_t(fd), 0, 0, 0, 0, 0};
    if (tunix_service_binding_control(TU_BINDING_ENROLL, &message))
        return nullptr;
    return reinterpret_cast<void*>(message.control);
}
}

extern "C" void tunix_terminal_direct_statistics(struct tunix_terminal_direct_stats* output) {
#if TUNIX_SELF_TESTS
    output->requests = __atomic_load_n(&statistics.requests, __ATOMIC_RELAXED);
    output->completed = __atomic_load_n(&statistics.completed, __ATOMIC_RELAXED);
    output->waits = __atomic_load_n(&statistics.waits, __ATOMIC_RELAXED);
    output->copy_faults = __atomic_load_n(&statistics.copy_faults, __ATOMIC_RELAXED);
    output->read_deliveries = __atomic_load_n(&statistics.read_deliveries, __ATOMIC_RELAXED);
    output->read_cancellations = __atomic_load_n(&statistics.read_cancellations, __ATOMIC_RELAXED);
#else
    *output = {};
#endif
}

namespace {
Result write(void* binding, const void* source, size_t bytes) {
    auto* control = static_cast<tunix_terminal_control_page*>(binding);
    if (!control || !(control->rights & TU_RIGHT_WRITE))
        return {};
    auto* request = reinterpret_cast<tunix_terminal_request_page*>(control->request_address);
    auto* response =
        reinterpret_cast<const tunix_terminal_response_page*>(control->response_address);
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
        const auto size =
            bytes - done < TU_TERMINAL_TRANSFER ? bytes - done : size_t(TU_TERMINAL_TRANSFER);
        if (tunix_copy_checked(request->data, static_cast<const uint8_t*>(source) + done, size)) {
            COUNT(copy_faults);
            __atomic_store_n(&request->busy, 0u, __ATOMIC_RELEASE);
            if (done) {
                return Result::completed(long(done));
            }
            return Result::completed(-EFAULT);
        }
        if (!opened(control)) {
            return Result::unknown();
        }
        request->operation = TU_TERMINAL_WRITE;
        request->size = unsigned(size);
        __atomic_store_n(&request->sequence, ++sequence, __ATOMIC_RELEASE);
        COUNT(requests);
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
        COUNT(completed);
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

Result read(void* binding, void* destination, size_t bytes) {
    auto* control = static_cast<tunix_terminal_control_page*>(binding);
    if (!control || !(control->rights & TU_RIGHT_READ))
        return {};
    const auto flags = control->flags;
    auto* request = reinterpret_cast<tunix_terminal_request_page*>(control->request_address);
    auto* response =
        reinterpret_cast<const tunix_terminal_response_page*>(control->response_address);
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
    const auto size = bytes < TU_TERMINAL_TRANSFER ? bytes : size_t(TU_TERMINAL_TRANSFER);
    request->operation = TU_TERMINAL_READ;
    request->size = unsigned(size);
    __atomic_store_n(&request->sequence, ++sequence, __ATOMIC_RELEASE);
    COUNT(requests);
    if (!await(control, response, sequence)) {
        return Result::unknown();
    }
    const auto returned = response->result;
    const auto token = response->token;
    const auto idle = response->argument;
    if (returned == -EAGAIN) {
        // Empty/busy input waits remain interruptible in the mediated path.
        COUNT(completed);
        __atomic_store_n(&request->busy, 0u, __ATOMIC_RELEASE);
        return {State::rejected_without_effects, 0};
    }
    if (returned < 0 || returned > long(size) || !token || idle > 1 ||
        response->size != unsigned(returned)) {
        return Result::unknown();
    }
    COUNT(completed);
    COUNT(read_deliveries);
    const bool copied = !tunix_copy_checked(destination, response->data, size_t(returned));
    if (!copied)
        COUNT(copy_faults);
    // Retirement replaces pages in place. Only a still-open control proves
    // that the completed copy used the original response throughout.
    if (!opened(control)) {
        return Result::unknown();
    }
    request->operation = TU_TERMINAL_ACK;
    request->size = 0;
    request->token = token;
    request->argument = copied;
    __atomic_store_n(&request->sequence, ++sequence, __ATOMIC_RELEASE);
    COUNT(requests);
    const bool acknowledged = await(control, response, sequence);
    const bool accepted = acknowledged && response->result == 0;
    if (acknowledged) {
        COUNT(completed);
        __atomic_store_n(&request->busy, 0u, __ATOMIC_RELEASE);
    }
    // Already copied bytes are never replayed because an ACK was lost. An
    // expired/withdrawn exposed snapshot is consumed by the service. Conversely,
    // EFAULT promises preservation only after a confirmed cancellation.
    if (!copied) {
        if (accepted)
            COUNT(read_cancellations);
        return accepted ? Result::completed(-EFAULT) : Result::unknown();
    }
    if (!returned && idle && (flags & TU_O_NONBLOCK))
        return Result::completed(-EAGAIN);
    return Result::completed(returned);
}
}

namespace tunix::dispatch {
const Adapter terminal_adapter{
    enroll,
    [](void* control) { return opened(static_cast<tunix_terminal_control_page*>(control)); }, read,
    write};
}
