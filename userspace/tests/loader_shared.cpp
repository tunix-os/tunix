// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <tunix/service_adapter.h>
#include <tunix/stream_service.h>
#include "../libc/service_stream_adapter.hpp"

extern "C" void loader_event(int);
extern "C" int __cxa_thread_atexit_impl(void (*)(void*), void*, void*);
extern "C" {
__thread int loader_tls = 11;
alignas(32768) static __thread volatile unsigned char loader_zero[96 * 1024];

int loader_touch() {
    auto address = reinterpret_cast<uintptr_t>(&loader_zero);
    asm volatile("" : "+r"(address));
    if (address & (32768u - 1))
        return -1;
    auto& last = loader_zero[sizeof(loader_zero) - 1];
    if (last != (loader_tls == 11 ? 0 : loader_tls))
        return -1;
    last = static_cast<unsigned char>(loader_tls + 1);
    return ++loader_tls;
}
}

namespace {
int identity;

void retire(void*) {
    loader_event(3);
}

__attribute__((constructor)) void start() {
    loader_event(1);
}

__attribute__((destructor)) void finish() {
    loader_event(2);
}
}

extern "C" int loader_register() {
    return __cxa_thread_atexit_impl(retire, nullptr, &identity);
}

extern "C" int loader_scope_value() {
    return 42;
}

// A real stream adapter fixture: use the same checked-copy/ACK implementation
// as built-in dispatch while keeping the callback code and cache in this DSO.
namespace {
struct AdapterWire {
    using Request = tunix_stream_request_page;
    using Response = tunix_stream_response_page;
    static constexpr unsigned interface = TU_INTERFACE_STREAM, transfer = TU_STREAM_TRANSFER,
                              read = TU_STREAM_READ, write = TU_STREAM_WRITE, ack = TU_STREAM_ACK;

    static void count(tunix::dispatch::Counter) {}
};

using Stream = tunix::dispatch::StreamAdapter<AdapterWire>;
tunix_service_control_page* controls[TU_OPEN_MAX];
uint32_t adapter_gate;
int selected_fd = -1;
unsigned adapter_calls, retire_busy, hold, entered, malformed, signal_once;

struct AdapterGuard {
    bool held = !__atomic_exchange_n(&adapter_gate, 1u, __ATOMIC_ACQUIRE);

    ~AdapterGuard() {
        if (held)
            __atomic_store_n(&adapter_gate, 0u, __ATOMIC_RELEASE);
    }
};

tunix_adapter_result operation(int fd, void* output, const void* input, size_t bytes,
                               bool writing) {
    if (fd != selected_fd || fd < 0 || fd >= TU_OPEN_MAX)
        return {};
    AdapterGuard guard;
    if (!guard.held)
        return {};
    ++adapter_calls;
    __atomic_store_n(&entered, 1u, __ATOMIC_RELEASE);
    while (__atomic_load_n(&hold, __ATOMIC_ACQUIRE))
        sched_yield();
    if (signal_once) {
        signal_once = 0;
        raise(SIGUSR1);
    }
    if (malformed)
        return {TU_ADAPTER_COMPLETED, 0, int64_t(bytes + 1)};
    auto*& control = controls[fd];
    if (!control || !Stream::opened(control))
        control = static_cast<tunix_service_control_page*>(Stream::enroll(unsigned(fd)));
    if (!control)
        return {};
    const auto result =
        writing ? Stream::write(control, input, bytes) : Stream::read(control, output, bytes);
    return {unsigned(result.state), 0, result.value};
}

tunix_adapter_result adapter_read(int fd, void* output, size_t bytes) {
    return operation(fd, output, nullptr, bytes, false);
}

tunix_adapter_result adapter_write(int fd, const void* input, size_t bytes) {
    return operation(fd, nullptr, input, bytes, true);
}

int adapter_retire() {
    if (retire_busy)
        return EBUSY;
    for (auto*& control : controls) {
        if (!control)
            continue;
        tunix_service_binding request{
            1, sizeof(request), TU_INTERFACE_STREAM, 0, -1, 0, control->identity, 0, 0, 0};
        const auto result = tunix_service_binding_control(TU_BINDING_RELEASE, &request);
        if (result && errno != ENOENT)
            return errno;
        control = nullptr;
    }
    return 0;
}
}

extern "C" {
const tunix_service_adapter* loader_adapter(int fd) {
    selected_fd = fd;
    static const tunix_service_adapter callbacks{
        1, sizeof(callbacks), 0, 0, adapter_read, adapter_write, adapter_retire};
    return &callbacks;
}

unsigned loader_adapter_calls() {
    return adapter_calls;
}

void loader_adapter_busy(unsigned value) {
    retire_busy = value;
}

void loader_adapter_hold(unsigned value) {
    if (value)
        __atomic_store_n(&entered, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&hold, value, __ATOMIC_RELEASE);
}

unsigned loader_adapter_entered() {
    return __atomic_load_n(&entered, __ATOMIC_ACQUIRE);
}

void loader_adapter_malformed(unsigned value) {
    malformed = value;
}

void loader_adapter_signal() {
    signal_once = 1;
}
}

extern "C" int shared_ifunc_impl();

extern "C" auto loader_ifunc_resolve() -> int (*)() {
    return shared_ifunc_impl;
}

extern "C" int loader_ifunc() __attribute__((ifunc("loader_ifunc_resolve")));
extern "C" {
int (*loader_ifunc_pointer)() = loader_ifunc;
}

// No relocation references this deliberately invalid IFUNC. dlsym must reject
// its result without losing the containing module or corrupting a later lookup.
extern "C" auto loader_bad_resolver() -> int (*)() {
    return nullptr;
}

extern "C" int loader_bad_ifunc() __attribute__((ifunc("loader_bad_resolver")));

extern "C" int loader_local_impl() {
    return 91;
}

extern "C" auto loader_local_resolver() -> int (*)() {
    return loader_local_impl;
}

extern "C" int loader_local_ifunc() __attribute__((ifunc("loader_local_resolver")));

extern "C" int loader_version();

extern "C" int loader_imported_version() {
    return loader_version();
}
