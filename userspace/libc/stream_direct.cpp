// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "service_stream_adapter.hpp"
#include <tunix/stream_service.h>

namespace {
struct Wire {
    using Request = tunix_stream_request_page;
    using Response = tunix_stream_response_page;
    static constexpr unsigned interface = TU_INTERFACE_STREAM, transfer = TU_STREAM_TRANSFER,
                              read = TU_STREAM_READ, write = TU_STREAM_WRITE, ack = TU_STREAM_ACK;

    static void count(tunix::dispatch::Counter) {}
};

using Stream = tunix::dispatch::StreamAdapter<Wire>;
}

namespace tunix::dispatch {
const Adapter stream_adapter{
    Wire::interface, Stream::activate,
    [](void* p) { return Stream::opened(static_cast<tunix_service_control_page*>(p)); },
    Stream::read, Stream::write};
}
