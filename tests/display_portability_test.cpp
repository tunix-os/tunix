// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "display_selection.hpp"
#include "native_pacing.h"
#include "native_topology.h"
#include <stdlib.h>
#include <string.h>
#include <tunix/display_layout.h>
#include <cassert>
#include <fcntl.h>
#include <tunix/display_metadata.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

// A watcher can see suppressed, reordered and new connectors. Ordinals
// are valid within one revision only. Retain only matching output leases.
static void topology_changes() {
    auto* t =
        static_cast<NativeTopology*>(calloc(1, sizeof(NativeTopology) + 3 * sizeof(NativeTarget)));
    assert(t);
    assert(index_targets(t) && !find_target(t, 9));
    const uint64_t outputs[] = {UINT64_MAX, 9, 0x100000009ull};
    for (unsigned i = 0; i < 3; ++i) {
        auto& target = t->targets[t->count++];
        target.mode.output = outputs[i];
        target.mode.provider = 23;
        target.mode.revision = 1;
        target.mode.timing = 899;
        target.mode.width = 1440;
        target.mode.height = 900;
        target.connector = i;
    }
    assert(index_targets(t));
    assert(find_target(t, outputs[0])->connector == 0);
    assert(find_target(t, outputs[1])->connector == 1);
    assert(find_target(t, outputs[2])->connector == 2);
    auto lease = find_target(t, outputs[1])->mode;
    t->count = 2;
    for (unsigned i = 0; i < t->count; ++i) {
        t->targets[i].connector = i;
        ++t->targets[i].mode.revision;
    }
    assert(index_targets(t) && !find_target(t, outputs[0]));
    auto* retained = find_target(t, outputs[1]);
    assert(retained->connector == 0 && same_target(&lease, &retained->mode));
    ++retained->mode.provider;
    assert(!same_target(&lease, &retained->mode));
    retained->mode = lease;
    ++retained->mode.timing;
    assert(!same_target(&lease, &retained->mode));
    t->targets[1].mode.output = lease.output;
    assert(!index_targets(t));
    free(t);
}

static void output_pacing() {
    NativePacing a{}, b{};
    constexpr uint64_t ms = 1000000, start = 50 * ms;
    const auto slow = frame_period_ns(50000), fast = frame_period_ns(144000);
    assert(slow == 20 * ms && fast == 6944444);
    assert(next_frame_delay_ms(&a, slow, ms) == 19);
    assert(next_frame_delay_ms(&b, fast, ms) == 6);
    assert(next_frame_delay_ms(&b, fast, fast) == 1);

    // Both heads see a press. The fast head may already have retired,
    // but advancing it must leave the slow head's buffer lease alone.
    assert(!advance_feedback(&a, slow, start, start, start + ms, true));
    assert(advance_feedback(&b, fast, start, start, start + ms, false));
    assert(!advance_feedback(&a, slow, start, start + ms, start + 2 * ms, true));
    assert(next_frame_delay_ms(&a, slow, 3 * ms) == 1);
    assert(next_frame_delay_ms(&a, slow, 3 * ms) == 17);

    // A stream of fresh presses cannot unpace key repeat. Once it ends,
    // a new burst can advance the next frame. Ignore stale or future input.
    for (unsigned n = 1; n <= 8; ++n) {
        const auto now = start + n * 10 * ms;
        assert(!advance_feedback(&a, slow, now, now, now, false));
    }
    const auto next = start + 100 * ms;
    assert(!advance_feedback(&a, slow, next, next - slow, next, false));
    assert(!advance_feedback(&a, slow, next, next + ms, next, false));
    assert(advance_feedback(&a, slow, next, next, next, false));
    assert(!advance_feedback(&b, fast, next, next, next + fast - ms, false));
}

// The display fixture is a separate executable built from published headers.
int main(int argc, char** argv) {
    assert(argc == 2);
    topology_changes();
    output_pacing();
    tunix_display_connector ordered[]{{1, 1440, 900, 0}, {1 | TU_DISPLAY_SEAT_OUTPUT, 800, 600, 0}};
    unsigned seat = TU_DISPLAY_CONNECTED_OUTPUT;
    assert(tunix::display::choose_connector(ordered, 2, seat) && seat == 1);
    ordered[1].enabled = TU_DISPLAY_SEAT_OUTPUT;
    seat = TU_DISPLAY_CONNECTED_OUTPUT;
    assert(!tunix::display::choose_connector(ordered, 2, seat));
    assert(tunix::display::choose_connector(ordered, 2, seat, true) && seat == 0);
    int pair[2];
    assert(socketpair(AF_UNIX, SOCK_SEQPACKET, 0, pair) == 0);
    char path[] = "/tmp/display-pixels-XXXXXX";
    const int backing = mkstemp(path);
    assert(backing >= 0 && !unlink(path) && !ftruncate(backing, 4096));
    auto* page = static_cast<unsigned char*>(
        mmap(nullptr, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, backing, 0));
    assert(page != MAP_FAILED);
    memset(page, 0xff, 4096);
    int events[2];
    assert(socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, events) == 0);
    pid_t child = fork();
    assert(child >= 0);
    if (!child) {
        close(pair[0]);
        assert(dup2(pair[1], 3) == 3 && dup2(backing, 4) == 4);
        assert(dup2(events[1], 5) == 5);
        execl(argv[1], argv[1], nullptr);
        _exit(127);
    }
    close(pair[1]);
    close(events[1]);
    unsigned connector = TU_DISPLAY_CONNECTED_OUTPUT;
    uint64_t provider;
    tunix_display_connector output;
    assert(!tunix::display::receive_connector(pair[0], connector, output, provider));
    tunix_display_open open{tunix_display_software_session(output.enabled),
                            connector,
                            output.width,
                            output.height,
                            provider,
                            1};
    tunix_display_query query{TU_DISPLAY_QUERY_METADATA, connector, 0, 0, provider, 0};
    tunix_display_metadata metadata{};
    auto inspect = [&] {
        assert(send(pair[0], &query, sizeof(query), 0) == sizeof(query));
        assert(recv(pair[0], &metadata, sizeof(metadata), MSG_TRUNC) == sizeof(metadata));
    };
    inspect();
    assert(!metadata.error && metadata.modes == 2 && metadata.refresh_mhz == 60000);
    const auto preferred = metadata.timing;
    query.revision = metadata.revision;
    ++query.mode;
    inspect();
    assert(!metadata.error && metadata.timing != preferred && metadata.refresh_mhz == 75000 &&
           (metadata.flags & TU_DISPLAY_CURRENT_MODE));
    tunix_display_checked_open checked{
        TU_DISPLAY_CHECKED_OPEN, 0, metadata.revision, metadata.output, metadata.timing, open};
    auto hotplug = [&](char event) {
        char ack;
        assert(send(events[0], &event, 1, 0) == 1 && recv(events[0], &ack, 1, 0) == 1 &&
               ack == event);
    };
    hotplug('-');
    inspect();
    assert(metadata.error == ESTALE);
    query.revision = 0;
    query.mode = 0;
    inspect();
    assert(!metadata.error && !(metadata.flags & TU_DISPLAY_CONNECTED));
    hotplug('+');
    assert(send(pair[0], &checked, sizeof(checked), 0) == sizeof(checked));
    tunix_display_linear_offer stale{};
    assert(recv(pair[0], &stale, sizeof(stale), MSG_TRUNC) == sizeof(stale) &&
           stale.layout.surface.error == ESTALE);
    query.mode = 1;
    inspect();
    assert(!metadata.error && metadata.revision != checked.revision &&
           metadata.output != checked.output);
    checked.revision = metadata.revision;
    checked.output = metadata.output;
    assert(send(pair[0], &checked, sizeof(checked), 0) == sizeof(checked));
    tunix_display_linear_offer layout{};
    const auto received = recv(pair[0], &layout, sizeof(layout), MSG_TRUNC);
    uint32_t stride;
    uint64_t offset;
    assert(received >= 0 &&
           tunix_display_decode_linear(&layout, received, open.version, output.width, output.height,
                                       &stride, &offset));
    for (unsigned y = 0; y < output.height; ++y)
        memset(page + offset + y * stride, y, output.width * 4);
    assert(send(pair[0], "p", 1, 0) == 1);
    uint64_t pending = 0;
    assert(recv(pair[0], &pending, sizeof(pending), MSG_TRUNC) == sizeof(pending) && pending);
    assert(munmap(page, 4096) == 0);
    close(backing);
    close(events[0]);
    close(pair[0]);
    int status;
    assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status));
}
