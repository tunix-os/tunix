#include <tunix/terminal_direct.h>
#include <tunix/checked_copy.h>
#include "wait_internal.hpp"

namespace {
// Cached addresses are permanent reservations, including after raw fork and
// retirement. A closed control forces rediscovery; no inherited mutex or global
// process-state ABI is needed. The actual request credit is shared by threads
// enrolling the same descriptor and is always acquired with a try-only CAS.
__thread tunix_terminal_control_page* cache[256];
__thread uint32_t attempted[8];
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
        tunix_terminal_message wait{};
        wait.token = control->identity;
        wait.argument = sequence;
        COUNT(waits);
        if (tunix_terminal_service(TU_TERMINAL_WAIT, &wait))
            return false;
    }
    return opened(control) && __atomic_load_n(&response->sequence, __ATOMIC_ACQUIRE) == sequence;
}

tunix_terminal_control_page* connection(unsigned fd) {
    auto* control = __atomic_load_n(&cache[fd], __ATOMIC_ACQUIRE);
    if (control && opened(control))
        return control;
    const auto mask = uint32_t(1) << (fd % 32);
    if (control) {
        // Raw fork retains closed pages at these addresses. No atfork handler
        // or inherited libc lock is required to discard this cached enrollment.
        __atomic_store_n(&cache[fd], static_cast<tunix_terminal_control_page*>(nullptr),
                         __ATOMIC_RELEASE);
        __atomic_fetch_and(&attempted[fd / 32], ~mask, __ATOMIC_RELAXED);
    }
    if (__atomic_fetch_or(&attempted[fd / 32], mask, __ATOMIC_RELAXED) & mask)
        return nullptr;
    tunix_terminal_message message{};
    message.argument = fd;
    if (tunix_terminal_service(TU_TERMINAL_ENROLL, &message))
        return nullptr;
    control = reinterpret_cast<tunix_terminal_control_page*>(message.token);
    __atomic_store_n(&cache[fd], control, __ATOMIC_RELEASE);
    return opened(control) ? control : nullptr;
}
}

extern "C" void __tunix_terminal_reset(int fd) {
    if (fd < 0) {
        for (auto& bits : attempted)
            __atomic_store_n(&bits, 0u, __ATOMIC_RELAXED);
    } else if (fd < 256) {
        __atomic_fetch_and(&attempted[unsigned(fd) / 32], ~(uint32_t(1) << (unsigned(fd) % 32)),
                           __ATOMIC_RELAXED);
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

extern "C" bool __tunix_terminal_write(int fd, const void* source, size_t bytes, ssize_t* result) {
    if (fd < 0 || fd >= 256 || !bytes || bytes > INT64_MAX)
        return false;
    const int saved_errno = errno;
    auto* control = connection(unsigned(fd));
    errno = saved_errno;
    if (!control || !(control->rights & TU_RIGHT_WRITE))
        return false;
    auto* request = reinterpret_cast<tunix_terminal_request_page*>(control->request_address);
    auto* response =
        reinterpret_cast<const tunix_terminal_response_page*>(control->response_address);
    if (!request || !response || !opened(control))
        return false; // Closed fork/retirement pages contain only zeroes.
    uint32_t expected = 0;
    if (!__atomic_compare_exchange_n(&request->busy, &expected, 1u, false, __ATOMIC_ACQUIRE,
                                     __ATOMIC_RELAXED))
        return false; // Never wait for a writer interrupted by this signal handler.
    size_t done = 0;
    while (done < bytes) {
        auto sequence = __atomic_load_n(&request->sequence, __ATOMIC_ACQUIRE);
        if (sequence == UINT32_MAX) {
            __atomic_store_n(&request->busy, 0u, __ATOMIC_RELEASE);
            if (!done)
                return false;
            break;
        }
        const auto size =
            bytes - done < TU_TERMINAL_TRANSFER ? bytes - done : size_t(TU_TERMINAL_TRANSFER);
        if (tunix_copy_checked(request->data, static_cast<const uint8_t*>(source) + done, size)) {
            COUNT(copy_faults);
            __atomic_store_n(&request->busy, 0u, __ATOMIC_RELEASE);
            if (done) {
                *result = ssize_t(done);
                return true;
            }
            errno = EFAULT;
            *result = -1;
            return true;
        }
        if (!opened(control)) {
            errno = EIO;
            *result = -1;
            return true;
        }
        request->operation = TU_TERMINAL_WRITE;
        request->size = unsigned(size);
        __atomic_store_n(&request->sequence, ++sequence, __ATOMIC_RELEASE);
        COUNT(requests);
        if (!await(control, response, sequence)) {
            // A published timeout is uncertain. Poison this credit: no replay,
            // no reuse, and no fake short result hiding the risk.
            errno = EIO;
            *result = -1;
            return true;
        }
        const auto returned = response->result;
        if (!opened(control) ||
            __atomic_load_n(&response->sequence, __ATOMIC_ACQUIRE) != sequence ||
            returned < -4095 || returned > long(size)) {
            errno = EIO;
            *result = -1;
            return true;
        }
        COUNT(completed);
        if (returned <= 0) {
            __atomic_store_n(&request->busy, 0u, __ATOMIC_RELEASE);
            if (done)
                *result = ssize_t(done);
            else if (returned < 0) {
                errno = int(-returned);
                *result = -1;
            } else
                *result = 0;
            return true;
        }
        done += size_t(returned);
        if (returned < long(size))
            break;
    }
    __atomic_store_n(&request->busy, 0u, __ATOMIC_RELEASE);
    *result = ssize_t(done);
    return true;
}

extern "C" bool __tunix_terminal_read(int fd, void* destination, size_t bytes, ssize_t* result) {
    if (fd < 0 || fd >= 256 || !bytes || bytes > INT64_MAX)
        return false;
    const int saved_errno = errno;
    auto* control = connection(unsigned(fd));
    errno = saved_errno;
    if (!control || !(control->rights & TU_RIGHT_READ))
        return false;
    const auto flags = control->flags;
    auto* request = reinterpret_cast<tunix_terminal_request_page*>(control->request_address);
    auto* response =
        reinterpret_cast<const tunix_terminal_response_page*>(control->response_address);
    if (!request || !response || !opened(control))
        return false;
    uint32_t expected = 0;
    if (!__atomic_compare_exchange_n(&request->busy, &expected, 1u, false, __ATOMIC_ACQUIRE,
                                     __ATOMIC_RELAXED))
        return false;
    auto sequence = __atomic_load_n(&request->sequence, __ATOMIC_ACQUIRE);
    if (sequence > UINT32_MAX - 2) {
        __atomic_store_n(&request->busy, 0u, __ATOMIC_RELEASE);
        return false;
    }
    const auto size = bytes < TU_TERMINAL_TRANSFER ? bytes : size_t(TU_TERMINAL_TRANSFER);
    request->operation = TU_TERMINAL_READ;
    request->size = unsigned(size);
    __atomic_store_n(&request->sequence, ++sequence, __ATOMIC_RELEASE);
    COUNT(requests);
    if (!await(control, response, sequence)) {
        errno = EIO;
        *result = -1;
        return true;
    }
    const auto returned = response->result;
    const auto token = response->token;
    const auto idle = response->argument;
    if (returned == -EAGAIN) {
        // Empty/busy input waits remain interruptible in the mediated path.
        COUNT(completed);
        __atomic_store_n(&request->busy, 0u, __ATOMIC_RELEASE);
        return false;
    }
    if (returned < 0 || returned > long(size) || !token || idle > 1 ||
        response->size != unsigned(returned)) {
        errno = EIO;
        *result = -1;
        return true;
    }
    COUNT(completed);
    COUNT(read_deliveries);
    const bool copied = !tunix_copy_checked(destination, response->data, size_t(returned));
    if (!copied)
        COUNT(copy_faults);
    // Retirement replaces pages in place. Only a still-open control proves
    // that the completed copy used the original response throughout.
    if (!opened(control)) {
        errno = EIO;
        *result = -1;
        return true;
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
        errno = accepted ? EFAULT : EIO;
        *result = -1;
    } else if (!returned && idle && (flags & TU_O_NONBLOCK)) {
        errno = EAGAIN;
        *result = -1;
    } else {
        *result = returned;
    }
    return true;
}
