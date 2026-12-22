// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "service_stream_adapter.hpp"
#include <tunix/terminal_direct.h>

namespace {
#if TUNIX_SELF_TESTS
__thread tunix_terminal_direct_stats statistics;
#endif
struct Wire {
    using Request = tunix_terminal_request_page;
    using Response = tunix_terminal_response_page;
    static constexpr unsigned interface = TU_INTERFACE_TERMINAL, transfer = TU_TERMINAL_TRANSFER,
                              read = TU_TERMINAL_READ, write = TU_TERMINAL_WRITE,
                              ack = TU_TERMINAL_ACK;

    static void count(tunix::dispatch::Counter which) {
#if TUNIX_SELF_TESTS
        uint64_t* field = nullptr;
        switch (which) {
        case tunix::dispatch::Counter::requests:
            field = &statistics.requests;
            break;
        case tunix::dispatch::Counter::completed:
            field = &statistics.completed;
            break;
        case tunix::dispatch::Counter::waits:
            field = &statistics.waits;
            break;
        case tunix::dispatch::Counter::copy_faults:
            field = &statistics.copy_faults;
            break;
        case tunix::dispatch::Counter::read_deliveries:
            field = &statistics.read_deliveries;
            break;
        case tunix::dispatch::Counter::read_cancellations:
            field = &statistics.read_cancellations;
            break;
        }
        __atomic_fetch_add(field, uint64_t(1), __ATOMIC_RELAXED);
#else
        (void)which;
#endif
    }
};

using Stream = tunix::dispatch::StreamAdapter<Wire>;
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

namespace tunix::dispatch {
const Adapter terminal_adapter{
    Wire::interface, Stream::activate,
    [](void* p) { return Stream::opened(static_cast<tunix_service_control_page*>(p)); },
    Stream::read, Stream::write};
}
