// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

// Display-only SDK fixture. FD 3 carries the ordinary seqpacket setup wire.
// FD 4 is a shared page supplied by the test launcher for pixel inspection.
#include <tunix/display_layout.h>
#include <tunix/driver/display_state.hpp>
#include <tunix/display_metadata.h>
#include <errno.h>
#include <poll.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <stdint.h>

namespace {
constexpr unsigned width = 5, height = 3, pitch = 32;
constexpr uint64_t provider = 99;
uint64_t revision = 37, connector = 832;
bool connected = true;

template <class T> bool publish(const T& record) {
    return send(3, &record, sizeof(record), 0) == sizeof(record);
}

bool answer(const tunix_display_query& query) {
    tunix_display_metadata reply{};
    reply.version = TU_DISPLAY_QUERY_METADATA;
    reply.provider = provider;
    reply.revision = revision;
    if (query.provider != provider || (query.revision && query.revision != revision))
        reply.error = ESTALE;
    else if (query.connector != 1 || query.mode >= 2)
        reply.error = ENOENT;
    else if (!connected)
        reply.output = connector;
    else {
        reply.output = connector;
        reply.timing = query.mode ? 605 : 117;
        reply.flags = TU_DISPLAY_CONNECTED |
                      (query.mode ? TU_DISPLAY_CURRENT_MODE : TU_DISPLAY_PREFERRED_MODE);
        reply.modes = 2;
        reply.width = width;
        reply.height = height;
        reply.refresh_mhz = query.mode ? 75000 : 60000;
    }
    return publish(reply);
}
}

int main() {
    const struct {
        tunix_display_inventory header;
        tunix_display_connector outputs[2];
    } inventory{
        {1, 2, provider},
        {{}, {1 | TU_DISPLAY_LINEAR_AVAILABLE | TU_DISPLAY_HAS_METADATA, width, height, 0}}};

    if (!publish(inventory))
        return 1;
    for (;;) {
        // The separate fixture descriptor injects a physical connector event.
        // The client still observes topology only through production requests.
        pollfd fds[]{{3, POLLIN, 0}, {5, POLLIN, 0}};
        if (poll(fds, 2, -1) < 0) {
            if (errno == EINTR)
                continue;
            return 1;
        }
        if (fds[1].revents) {
            char event;
            if (recv(5, &event, 1, 0) != 1 || event != (connected ? '-' : '+'))
                return 1;
            connected = !connected;
            ++revision;
            if (connected)
                ++connector;
            if (send(5, &event, 1, 0) != 1)
                return 1;
            continue;
        }
        uint32_t type = 0;
        if (recv(3, &type, sizeof(type), MSG_PEEK | MSG_TRUNC) < ssize_t(sizeof(type)))
            return 1;
        if (type == TU_DISPLAY_QUERY_METADATA) {
            tunix_display_query query{};
            if (recv(3, &query, sizeof(query), MSG_TRUNC) != sizeof(query) || !answer(query))
                return 1;
            continue;
        }
        tunix_display_checked_open checked{};
        if (type != TU_DISPLAY_CHECKED_OPEN ||
            recv(3, &checked, sizeof(checked), MSG_TRUNC) != sizeof(checked))
            return 1;
        const auto& open = checked.session;
        tunix_display_linear_offer offer{
            {{TU_DISPLAY_LINEAR_SESSION, 0, 7, 4096, 8192}, pitch, 0}, TU_DISPLAY_XRGB8888, 0, 64};
        if (checked.revision != revision || checked.output != connector || checked.timing != 605)
            offer.layout.surface.error = ESTALE;
        else if (!connected || open.provider != provider || open.connector != 1 ||
                 open.version != TU_DISPLAY_LINEAR_SESSION || open.width != width ||
                 open.height != height)
            offer.layout.surface.error = EINVAL;
        if (!publish(offer))
            return 1;
        if (!offer.layout.surface.error)
            break;
    }
    // The fixture's control socket drives the hardware timeline explicitly.
    // Keep the source pinned even after the last peer has closed its mapping.
    using namespace tunix::display;
    Output output;
    Lease owner(output, present), renderer(output, render);
    ScanoutReader plane(output);
    Surface source(owner, renderer, {605, width, height});
    Surface displaced(owner, renderer, {605, width, height});
    uint64_t first;
    if (displaced.submit(owner, true, nullptr, 0, 1, first) != Result::ok ||
        !plane.switched(displaced, first))
        return 1;
    char signal;
    uint64_t fence, content;
    if (recv(3, &signal, 1, 0) != 1 || signal != 'p' ||
        source.submit(owner, true, nullptr, 0, 2, fence) != Result::ok ||
        plane.switched(source, 0) || !displaced.in_use() || !plane.switched(source, fence) ||
        !displaced.collect(owner, first))
        return 1;
    if (!publish(fence) || source.acquire(renderer, content) != Result::busy ||
        recv(3, &signal, 1, 0) != 0)
        return 1;
    output.disconnect();
    output.revoke(owner);
    if (!source.in_use())
        return 1;
    const auto* page =
        static_cast<const uint8_t*>(mmap(nullptr, 4096, PROT_READ, MAP_SHARED, 4, 0));
    if (page == MAP_FAILED)
        return 1;
    for (unsigned y = 0; y < height; ++y)
        for (unsigned x = 0; x < pitch; ++x)
            if (page[64 + y * pitch + x] != (x < width * 4 ? y : 0xff))
                return 1;
    for (unsigned x = 0; x < 64; ++x)
        if (page[x] != 0xff)
            return 1;
    return plane.drained() && source.collect(owner, fence) && !source.in_use() &&
                   !munmap(const_cast<uint8_t*>(page), 4096)
               ? 0
               : 1;
}
