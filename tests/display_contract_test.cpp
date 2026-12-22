// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "data/driver-sdk/include/tunix/driver/display_pixels.hpp"
#include "userspace/libc/display_selection.hpp"
#include <tunix/display_layout.h>
#include <cassert>

using namespace tunix::display;
using enum Result;

int main() {
    const tunix_display_connector connectors[]{{}, {1, 0, 1080, 0}, {1, 1920, 1080, 0}};
    unsigned connector = TU_DISPLAY_CONNECTED_OUTPUT;
    assert(!choose_connector(connectors, 2, connector));
    assert(choose_connector(connectors, 3, connector) && connector == 2);
    connector = 0;
    assert(!choose_connector(connectors, 3, connector) && connector == 0);

    tunix_display_layout_offer pitched{{TU_DISPLAY_PITCH_SESSION, 0, 1, 4096, 8192}, 64, 0};
    uint32_t stride = 0;
    assert(tunix_display_decode_pitch(&pitched, sizeof(pitched), TU_DISPLAY_PITCH_SESSION, 8, 64,
                                      &stride));
    assert(stride == 64);
    assert(!tunix_display_decode_pitch(&pitched, sizeof(pitched), TU_DISPLAY_PITCH_SESSION, 8, 65,
                                       &stride));
    assert(!tunix_display_decode_pitch(&pitched, sizeof(pitched.surface), TU_DISPLAY_PITCH_SESSION,
                                       8, 64, &stride));
    pitched.surface.version = 1;
    assert(tunix_display_decode_pitch(&pitched, sizeof(pitched.surface), 1, 8, 64, &stride));
    assert(stride == 32);

    tunix_display_linear_offer linear{
        {{TU_DISPLAY_LINEAR_SESSION, 0, 1, 4096, 8192}, 32, 0}, TU_DISPLAY_XRGB8888, 0, 4000};
    uint64_t offset;
    const auto valid_linear = [&] {
        return tunix_display_decode_linear(&linear, sizeof(linear), TU_DISPLAY_LINEAR_SESSION, 5, 3,
                                           &stride, &offset);
    };
    assert(valid_linear() && offset == 4000 && stride == 32);
    linear.pixel_offset += 4;
    assert(!valid_linear()); // Last padded row crosses into the command page.
    linear.pixel_offset = UINT64_MAX - 3;
    assert(!valid_linear());
    linear.pixel_offset = 1;
    assert(!valid_linear());
    linear.pixel_offset = 0;
    linear.format = 0;
    assert(!valid_linear());

    Mode mode{1, 1920, 1080};
    assert(fits(mode, 7680, 8294400) && !fits(mode, 7680, 8294399));
    assert(!fits(mode, UINT64_MAX - 3, UINT64_MAX));

    PresentationSlot command{1, 8, 2, 0};
    PresentationSnapshot snapshot{};
    Damage wire[]{{1, 2, 3, 4}, {8, 9, 1, 1}}, scratch[2];
    assert(snapshot_presentation(command, wire, 2, scratch, 2, mode, 1, snapshot) == ok);
    wire[1].x = UINT32_MAX;
    assert(scratch[1].x == 8 && snapshot.count == 2 && snapshot.content == 8);
    assert(snapshot_presentation(command, wire, 2, scratch, 2, mode, 1, snapshot) == invalid);
    command.count = UINT32_MAX;
    assert(snapshot_presentation(command, wire, 2, scratch, 2, mode, 1, snapshot) == invalid);
    command = {2, 9, 0, PresentationSlot::full};
    assert(snapshot_presentation(command, nullptr, 0, nullptr, 0, mode, 1, snapshot) == stale);
    assert(snapshot_presentation(command, nullptr, 0, nullptr, 0, mode, 2, snapshot) == ok);
    assert(snapshot.full && !snapshot.count);

    {
        Output out;
        Lease renderer(out, render), owner(out, present);
        Surface surface(owner, renderer, {1, 2, 2});
        uint32_t source[]{1, 2, 77, 3, 4, 77}, dest[]{0, 0, 99, 0, 0, 99};
        LinearPixels pixels{reinterpret_cast<uint8_t*>(source),
                            reinterpret_cast<uint8_t*>(dest),
                            12,
                            12,
                            sizeof(source),
                            sizeof(dest)};
        uint64_t token{};
        assert(stage_pixels(surface, owner, pixels, snapshot, nullptr, token) == ok);
        assert(dest[1] == 2 && dest[4] == 4 && dest[2] == 99 && dest[5] == 99);
        assert(surface.retired(token) && surface.collect(owner, token));
        PresentationSnapshot patch{10, 1, false};
        Damage edge{1, 1, 1, 1};
        source[0] = source[4] = 8;
        assert(stage_pixels(surface, renderer, pixels, patch, &edge, token) == denied);
        assert(dest[4] == 4);
        assert(stage_pixels(surface, owner, pixels, patch, &edge, token) == ok);
        assert(dest[4] == 8 && dest[0] == 1);
    }

    unsigned charges = 0;
    Output output;
    Lease admin(output, modeset), peer(output, modeset), reader(output, query);
    auto reserve = [&](Reservation& slot) {
        ++charges;
        slot.context = &charges;
        slot.release = [](void* p) { --*static_cast<unsigned*>(p); };
        return true;
    };
    Transaction first, second;
    auto prepare = [&](const Lease& lease, Transaction& id) {
        return output.prepare(lease, output.generation(), mode, 7680, 8294400, id, reserve);
    };
    assert(output.prepare(admin, 1, mode, 7680, 8294400, first, [&](Reservation& slot) {
        reserve(slot);
        return false;
    }) == no_memory);
    assert(charges == 0 && output.generation() == 1);
    assert(prepare(reader, first) == denied && prepare(admin, first) == ok);
    assert(!output.abort(peer, first) && output.abort(admin, first) && charges == 0);
    assert(prepare(admin, second) == ok);
    assert(output.submit(admin, first) == stale && output.submit(peer, second) == denied);
    assert(output.submit(admin, second) == ok && !output.abort(admin, second));
    Reservation old;
    assert(!output.activated(first, old) && output.activated(second, old));
    assert(!output.activated(second, old) && output.active().id == mode.id);

    Lease renderer(output, render), lane(output, present), slow(output, present);
    Surface front(lane, renderer, mode), back(lane, renderer, mode), stalled(slow, renderer, mode);
    uint64_t a, b, c, content;
    Damage edits[]{{0, 0, 8, 16}, {1912, 1064, 8, 16}};
    assert(front.acquire(lane, content) == denied && front.acquire(renderer, content) == ok &&
           !content);
    assert(front.submit(lane, false, edits, 2, 1, a) == invalid);
    assert(front.submit(lane, true, nullptr, 0, 1, a) == ok);
    assert(stalled.submit(slow, true, nullptr, 0, 1, c) == ok && stalled.retired(c));
    assert(back.submit(lane, true, nullptr, 0, 2, b) == ok);
    Output elsewhere;
    ScanoutReader other_plane(elsewhere);
    assert(!other_plane.switched(back, b) && back.in_use());
    assert(front.acquire(renderer, content) == busy && front.retired(a));
    assert(!front.collect(slow, a) && front.collect(lane, a));
    assert(front.acquire(renderer, content) == ok && content == 1);
    // Reconstruct frame 3 from this buffer's frame 1, replaying both edits.
    assert(front.submit(lane, false, edits, 2, 3, a) == ok);
    assert(stalled.submit(slow, true, nullptr, 0, 2, c) == busy);
    assert(back.retired(b) && back.collect(lane, b));
    edits[1].width = UINT32_MAX;
    assert(back.submit(lane, false, edits, 2, 4, b) == invalid);
    assert(back.content_generation() == 2);

    output.revoke(lane);
    assert(output.active().id == mode.id && front.in_use());
    assert(front.retired(a) && !front.retired(a));
    assert(back.submit(lane, true, nullptr, 0, 4, b) == stale);
    assert(prepare(admin, first) == ok && output.submit(admin, first) == ok);
    assert(output.activated(first, old) && charges == 2);
    old.reset(); // Backend proved displaced scanout is idle.
    assert(charges == 1 && !output.quiesced());
    assert(prepare(admin, first) == ok && output.submit(admin, first) == ok);
    output.disconnect();
    assert(charges == 2 && !output.abort(admin, first));
    assert(!output.rejected(second) && output.rejected(first) && charges == 1);
    assert(prepare(admin, second) == stale && output.quiesced() && charges == 0);
}
