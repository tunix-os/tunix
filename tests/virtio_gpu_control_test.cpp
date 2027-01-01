// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "userspace/services/display/virtio/virgl_batch.hpp"
#include "userspace/services/display/virtio/virgl_flights.hpp"
#include "userspace/services/display/virtio/virgl_transfers.hpp"
#include "userspace/services/display/virtio/presentation.hpp"
#include "userspace/services/display/virtio/surface_arena.hpp"
#include "userspace/services/display/virtio/render_commands.hpp"
#include "userspace/services/display/virtio/geometry.hpp"
#include <cassert>
#include <initializer_list>

using namespace tunix::display::virtio;

namespace {
struct DamageOwner {
    uint64_t sequence{};
    bool lose_flush{};
    unsigned transfers{}, flushes{}, selects{};
    uint64_t flush_area{};

    uint64_t fence() {
        return ++sequence;
    }

    bool definite_refusal() const {
        return false;
    }

    template <class Command> bool execute(const Command&) {
        return true;
    }

    bool execute(const SetScanout&) {
        ++selects;
        return true;
    }

    bool execute(const Transfer&) {
        ++transfers;
        return true;
    }

    bool execute(const Flush& f) {
        ++flushes;
        flush_area += uint64_t(f.rectangle.width) * f.rectangle.height;
        return !lose_flush;
    }

    template <class Command, class Encode> bool batch(size_t count, Encode encode) {
        for (size_t i = 0; i < count; ++i) {
            Command cmd;
            if (!encode(cmd, fence()) || !execute(cmd))
                return false;
        }
        return true;
    }
};

void verify_prepare_failure() {
    struct Owner {
        unsigned step{}, fail_at{};
        bool definite{}, lose_cleanup{};

        uint64_t fence() const {
            return step + 1;
        }

        bool definite_refusal() const {
            return definite;
        }

        bool execute(const Create&) {
            return ++step != fail_at;
        }

        bool execute(const Attach&) {
            return ++step != fail_at;
        }

        bool execute(const Resource&) {
            ++step;
            return !lose_cleanup;
        }
    };

    for (unsigned step : {1u, 2u}) {
        for (bool definite : {false, true}) {
            Owner owner{0, step, definite, false};
            Resource2D resource;
            assert(!resource.prepare(owner, {1, 2, 2}, 1, 0x1000, 16));
            assert(resource.indeterminate() == !definite);
            assert(owner.step == (step == 2 && definite ? 3u : step));
        }
    }
    Owner owner{0, 2, true, true};
    Resource2D resource;
    assert(!resource.prepare(owner, {1, 2, 2}, 1, 0x1000, 16) && resource.indeterminate());
}

void verify_damage() {
    using tunix::display::Damage;
    Resource2D front;
    DamageOwner owner;
    assert(front.prepare(owner, {1, 1920, 1080}, 1, 0x1000, 1920 * 1080 * 4));
    const Damage invalid[]{{0, 0, 1, 1}, {1919, 1079, 2, 1}};
    assert(!front.refresh(owner, invalid, 2));
    assert(!owner.transfers && !owner.flushes);
    const Damage corners[]{{0, 0, 1, 1}, {1919, 1079, 1, 1}};
    assert(front.refresh(owner, corners, 2));
    assert(owner.transfers == 2 && owner.flushes == 2 && owner.flush_area == 2);
    const Damage adjacent[]{{0, 0, 4, 8}, {4, 0, 4, 8}};
    assert(front.refresh(owner, adjacent, 2));
    assert(owner.transfers == 4 && owner.flushes == 3 && owner.flush_area == 66);
    const unsigned output = 3;
    assert(front.refresh(owner, adjacent, 1, &output));
    assert(owner.selects == 1 && owner.transfers == 5 && owner.flushes == 4);
    assert(owner.flush_area == 66 + 1920u * 1080);
}

void verify_lane_retirement() {
    using namespace tunix::display;
    DamageOwner owner;
    Mode mode{1, 2, 2};
    Resource2D resource;
    assert(resource.prepare(owner, mode, 1, 0x1000, 16));
    Output output;
    Lease draw(output, render), present_lease(output, present);
    uint8_t source[16]{}, backing[16]{};
    LinearPixels pixels{source, backing, 8, 8, 16, 16};
    PresentationLane lane(present_lease, draw, mode, resource, pixels);
    using enum PresentationLane::Outcome;
    PresentationSlot slot{1, 1, 0, PresentationSlot::full};
    uint64_t token{};
    Result result{};
    auto submit = [&] {
        return lane.present(owner, slot, nullptr, 0, nullptr, 0, slot.sequence, token, result);
    };
    assert(submit() == completed && token && result == Result::ok);
    assert(submit() == refused && result == Result::stale);
    slot.sequence = slot.content = 2;
    assert(submit() == refused && result == Result::busy);
    assert(!lane.collected(token + 1) && lane.collected(token));
    owner.lose_flush = true;
    assert(submit() == device_uncertain);
    const auto uploads = owner.transfers;
    assert(!lane.collected(token) && submit() == device_uncertain && owner.transfers == uploads);
}

}

static void verify_render_names() {
    Header h = request(0x207, 9);
    h.context = 3;
    auto resolve = [](uint32_t name, RenderAccess access, RenderView& view) {
        if (name != (access == RenderAccess::sample ? 1u : 2u))
            return false;
        view = {100 + name, 64, 32};
        return true;
    };
    RenderBlit blit{{1, 63, 31, 1, 1}, {2, 0, 0, 64, 32}};
    BlitSubmission out{};
    assert(encode_blit(blit, h, resolve, out));
    assert(out.src.handle == 101 && out.dst.handle == 102 && out.header.context == 3);
    blit.destination.name = 101;
    assert(!encode_blit(blit, h, resolve, out));
    blit.destination.name = 1;
    assert(!encode_blit(blit, h, resolve, out));
    blit.destination.name = 2;
    blit.source.width = UINT32_MAX;
    assert(!encode_blit(blit, h, resolve, out));
    blit.source.width = 0;
    assert(!encode_blit(blit, h, resolve, out));
}

static void verify_virgl_batch() {
    using namespace tunix::display::virtio;
    static_assert(virgl_color_bytes(10) == 1 && virgl_color_bytes(64) == 1);
    static_assert(virgl_color_bytes(65) == 2 && virgl_color_bytes(1) == 4);
    // Eight-bit RGBA and RGBX images keep their pitch across color spaces.
    for (unsigned format : {1u, 2u, 67u, 134u, 100u, 101u, 104u, 230u}) {
        assert(virgl_color_bytes(format) == 4);
        assert(!virgl_depth_bytes(format));
    }
    static_assert(!virgl_color_bytes(19) && !virgl_color_bytes(0xffffffff));
    auto resolve = [](uint32_t& id, VirglUse use, uint32_t format) {
        if (id == 8 && use == VirglUse::surface && format == 20) {
            id = 43;
            return true;
        }
        if (id != 7 || use != VirglUse::sample)
            return false;
        id = 42;
        return true;
    };
    auto check = [&](auto& data) {
        return translate_virgl(data, sizeof(data) / sizeof(data[0]), resolve);
    };
    uint32_t sample[]{(6u << 16) | (6u << 8) | 1u, 1, 7, 1, 0, 0, 0};
    assert(check(sample) && sample[2] == 42);
    uint32_t target[]{(5u << 16) | (8u << 8) | 1u, 1, 7, 1, 0, 0};
    assert(!check(target)); // Sample permission cannot construct a render target.
    uint32_t depth[]{(5u << 16) | (8u << 8) | 1u, 1, 8, 20, 0, 0};
    assert(check(depth) && depth[2] == 43);
    uint32_t truncated[]{(6u << 16) | (6u << 8) | 1u, 1, 7};
    assert(!check(truncated));
    uint32_t global_create[]{VIRGL_CMD0(VIRGL_CCMD_PIPE_RESOURCE_CREATE, 0, 0)};
    assert(!check(global_create));
    const uint32_t* rejected = nullptr;
    uint32_t bad_tail[]{VIRGL_CMD0(VIRGL_CCMD_NOP, 0, 0), global_create[0]};
    assert(!translate_virgl(bad_tail, 2, resolve, &rejected) && rejected == bad_tail + 1);
    // Rewriting every handle is important. Indirect draws can smuggle
    // a second buffer reference in the optional draw-count field.
    auto writable = [](uint32_t& id, VirglUse use, uint32_t) {
        if (id != 1 ||
            (use != VirglUse::indirect && use != VirglUse::storage && use != VirglUse::image))
            return false;
        id = 101;
        return true;
    };
    auto submit = [&](auto& words) {
        return translate_virgl(words, sizeof(words) / sizeof(words[0]), writable);
    };
    uint32_t indirect[1 + VIRGL_DRAW_VBO_SIZE_INDIRECT]{
        VIRGL_CMD0(VIRGL_CCMD_DRAW_VBO, 0, VIRGL_DRAW_VBO_SIZE_INDIRECT)};
    assert(!check(indirect));
    indirect[VIRGL_DRAW_VBO_INDIRECT_HANDLE] = 1;
    indirect[VIRGL_DRAW_VBO_INDIRECT_DRAW_COUNT_HANDLE] = 7;
    assert(!submit(indirect));
    indirect[VIRGL_DRAW_VBO_INDIRECT_HANDLE] = 1;
    indirect[VIRGL_DRAW_VBO_INDIRECT_DRAW_COUNT_HANDLE] = 1;
    assert(submit(indirect));
    assert(indirect[VIRGL_DRAW_VBO_INDIRECT_HANDLE] == 101 &&
           indirect[VIRGL_DRAW_VBO_INDIRECT_DRAW_COUNT_HANDLE] == 101);

    uint32_t dispatch[]{VIRGL_CMD0(VIRGL_CCMD_SET_SHADER_BUFFERS, 0, 8),
                        VIRGL_SHADER_COMPUTE,
                        0,
                        16,
                        32,
                        1,
                        0,
                        16,
                        0,
                        VIRGL_CMD0(VIRGL_CCMD_SET_SHADER_IMAGES, 0, 7),
                        VIRGL_SHADER_COMPUTE,
                        0,
                        1,
                        0,
                        0,
                        0,
                        1,
                        VIRGL_CMD0(VIRGL_CCMD_LAUNCH_GRID, 0, 8),
                        1,
                        1,
                        1,
                        2,
                        2,
                        2,
                        1,
                        0};
    assert(submit(dispatch) && dispatch[5] == 101 && !dispatch[8] && dispatch[16] == 101 &&
           dispatch[24] == 101);
    uint32_t invalid[]{
        VIRGL_CMD0(VIRGL_CCMD_SET_SHADER_IMAGES, 0, 6), VIRGL_SHADER_COMPUTE, 0, 1, 0, 0, 0};
    assert(!submit(invalid));
    uint32_t wrong_type[]{
        VIRGL_CMD0(VIRGL_CCMD_LAUNCH_GRID, VIRGL_OBJECT_SHADER, 8), 1, 1, 1, 2, 2, 2, 1, 0};
    assert(!submit(wrong_type));
    uint32_t raw_transfer[]{VIRGL_CMD0(VIRGL_CCMD_TRANSFER3D, 0, 0)};
    assert(!submit(raw_transfer));

    // Only the provider encodes DMA. Even a correctly formed packet must
    // fail if it arrives in the client command span.
    PixelCopy copy{};
    copy.encode({{9, 7, 8, 2, 3}, 16, 128, 4, 5}, 103, 107);
    assert(copy.words[VIRGL_RESOURCE_IW_RES_HANDLE] == 103);
    assert(copy.words[VIRGL_RESOURCE_IW_STRIDE] == 16);
    assert(copy.words[VIRGL_RESOURCE_IW_Z] == 5 && copy.words[VIRGL_RESOURCE_IW_D] == 1);
    assert(copy.words[VIRGL_COPY_TRANSFER3D_SRC_RES_HANDLE] == 107);
    assert(copy.words[VIRGL_COPY_TRANSFER3D_SRC_RES_OFFSET] == 128);
    assert(copy.words[VIRGL_COPY_TRANSFER3D_FLAGS] == VIRGL_COPY_TRANSFER3D_FLAGS_SYNCHRONIZED);
    assert(!submit(copy.words));
}

static void verify_submission_size() {
    constexpr auto lane = TU_RENDER_VIRGL_COMMAND_BYTES;
    constexpr auto raw = lane - TU_VIRGL_SNAPSHOT_BYTES - 2 * TU_VIRGL_UPLOAD_BYTES;
    assert(tunix_virgl_submit_fits({2, raw, 7, 0}, lane));
    assert(!tunix_virgl_submit_fits({2, raw + 4, 7, 0}, lane));
    assert(!tunix_virgl_submit_fits({2, raw, 7, 0}, raw + 2 * sizeof(tunix_virgl_box) - 1));
    assert(tunix_virgl_submit_fits({TU_VIRGL_UPLOADS_PER_SUBMIT, 0, 0, 0}, lane));
    assert(!tunix_virgl_submit_fits({TU_VIRGL_UPLOADS_PER_SUBMIT + 1, 0, 0, 0}, lane));
    assert(!tunix_virgl_submit_fits({UINT32_MAX, UINT32_MAX - 3, 1, 0}, UINT64_MAX));
    assert(tunix_virgl_submit_fits({0, 0, 9, 0}, 0));
    assert(tunix_virgl_submit_fits({0, 0, 9, TU_VIRGL_YIELD_REUSE}, 0));
    assert(tunix_virgl_submit_fits({0, 0, 9, TU_VIRGL_NATIVE_COLOR | TU_VIRGL_YIELD_REUSE}, 0));
    assert(!tunix_virgl_submit_fits({0, 4, 0, TU_VIRGL_NATIVE_COLOR}, 4));
    assert(!tunix_virgl_submit_fits({0, 0, 9, ~TU_VIRGL_YIELD_REUSE}, 0));
    assert(!tunix_virgl_submit_fits({0, 0, 0, 0}, lane));
    assert(!tunix_virgl_submit_fits({0, 7, 0, 0}, lane));
    assert(!tunix_virgl_submit_fits({0, 4, 0, 1}, lane));
}

static void verify_virgl_layout() {
    virgl_caps_v2 caps{};
    caps.max_texture_2d_size = caps.max_texture_3d_size = caps.max_texture_cube_size = 32768;
    caps.v1.max_texture_array_layers = 2048;
    caps.v1.max_samples = 8;
    constexpr unsigned rgba = VIRGL_FORMAT_R8G8B8A8_UNORM, dxt = VIRGL_FORMAT_DXT1_RGB;
    for (auto f : {rgba, dxt})
        caps.v1.sampler.bitmask[f / 32] |= 1u << (f % 32);
    caps.v1.render.bitmask[rgba / 32] |= 1u << (rgba % 32);

    uint64_t charge{};
    tunix_virgl_image a{volume, rgba, VIRGL_BIND_SAMPLER_VIEW, 7, 3, 4, 1, 2, 0, 0};
    assert(!validate_image(a, caps, charge) && charge == (7 * 3 * 4 + 3 * 1 * 2 + 1) * 4);
    a.last_level = 3;
    assert(validate_image(a, caps, charge) == EINVAL);
    a = {plane_array, rgba, VIRGL_BIND_RENDER_TARGET, 7, 3, 1, 17, 0, 4, 0};
    assert(!validate_image(a, caps, charge) && charge == 7 * 3 * 17 * 4 * 4);
    uint32_t span{};
    tunix_virgl_box box{{1, 0, 0, 7, 3}, 28, 0, 0, 0};
    assert(!validate_box(a, box, 4096, span)); // Resolve multisample storage first.
    a.samples = 16;
    assert(validate_image(a, caps, charge) == EINVAL);
    a = {cube_array, dxt, VIRGL_BIND_SAMPLER_VIEW, 9, 9, 1, 18, 3, 0, 0};
    assert(!validate_image(a, caps, charge) && charge == 18 * 8 * (9 + 1 + 1 + 1));
    box = {{1, 4, 0, 5, 9}, 32, 8, 0, 17};
    assert(validate_box(a, box, 88, span) && span == 80);
    assert(!validate_box(a, box, 87, span));
    box.rect.width = 3;
    assert(!validate_box(a, box, 88, span));
    box = {{1, 0, 0, 2, 2}, 8, 0, 2, 17};
    assert(validate_box(a, box, 8, span) && span == 8);
    box.z++;
    assert(!validate_box(a, box, 8, span));
    box.z = 0;
    box.offset = UINT64_MAX;
    assert(!validate_box(a, box, 8, span));
    a.layers--;
    assert(validate_image(a, caps, charge) == EINVAL);
    caps.max_texture_3d_size = INT32_MAX;
    a = {volume, rgba, VIRGL_BIND_SAMPLER_VIEW, INT32_MAX, INT32_MAX, INT32_MAX, 1, 0, 0, 0};
    assert(validate_image(a, caps, charge) == EOVERFLOW);
}

static void verify_transfer_bindings() {
    // Two upload slots and a readback range in one DMA grant. Model the
    // device at every ATTACH/DETACH, including a client that changes offsets.
    constexpr uint32_t page = 4096;
    TransferBindings bindings;
    uint32_t owner[5]{};
    unsigned attaches{}, detaches{};
    auto detach = [&](uint32_t id) {
        bool found = false;
        for (auto& current : owner)
            if (current == id) {
                current = 0;
                found = true;
            }
        assert(found);
        ++detaches;
    };
    auto attach = [&](uint32_t id, uint32_t base, uint32_t bytes) {
        assert(id && !(base % page) && bytes && !(bytes % page));
        assert(base + bytes <= 5 * page);
        for (auto current : owner)
            assert(current != id);
        for (auto i = base / page; i < (base + bytes) / page; ++i) {
            assert(!owner[i]);
            owner[i] = id;
        }
        ++attaches;
    };
    auto transfer = [&](uint32_t id, bool upload, uint32_t offset, uint32_t size) {
        const auto start = bindings.bind(id, upload, 5 * page, offset, size, attach, detach);
        assert(start <= offset && !((offset - start) % page));
        for (auto i = 0u; i < (offset - start) / page; ++i)
            assert(owner[i] != id);
        for (auto i = (offset - start) / page; i * page < offset + size; ++i)
            assert(owner[i] == id);
        return start;
    };
    assert(!transfer(1, true, 0, 2 * page));
    assert(transfer(2, false, 4 * page + 9, 17) == 9);
    assert(!transfer(1, true, 0, 2 * page));
    assert(transfer(1, true, 2 * page, 2 * page) == 2 * page);
    assert(!transfer(2, false, 4 * page, page));
    assert(attaches == 3 && detaches == 1);
    // A change of direction alone does not force a new mapping.
    assert(transfer(1, false, 1, page) == 1);
    assert(transfer(2, true, 4 * page + 7, 1) == 7);
    assert(attaches == 3 && detaches == 1);
    // Crossing the boundary requires both previous translations to be gone.
    assert(transfer(2, false, 3 * page + 1, page) == 1);
    assert(attaches == 4 && detaches == 3);
    assert(!transfer(3, true, 0, page));
    bindings.release(2, detach);
    assert(owner[0] == 3 && !owner[3]);
    assert(!transfer(3, false, 4 * page, page));
    assert(!transfer(4, true, 0, 5 * page));
    bindings.release(0, detach);
    // Spare capacity is not part of a synchronous read's DMA attachment.
    assert(transfer(5, false, 2 * page + 1, page) == 1);
    assert(!owner[1] && owner[2] == 5 && owner[3] == 5 && !owner[4]);
    assert(!transfer(5, false, 2 * page, 3 * page) && owner[4] == 5);
    bindings.release(0, detach);
    assert(attaches == detaches);

    // After a large transfer, small uploads alternating between resources
    // touch only their own pages. Repeated slices on one may widen in both
    // directions. No translation may survive an overlapping readback.
    assert(transfer(6, true, 3 * page + 4, 7) == 4);
    assert(!owner[2] && owner[3] == 6 && !owner[4]);
    assert(transfer(7, true, 2 * page + 9, page) == 9);
    assert(!owner[1] && owner[2] == 7 && owner[3] == 7 && !owner[4]);
    assert(transfer(7, true, page + 2, 5) == 2 && owner[1] == 7 && owner[3] == 7);
    assert(transfer(8, false, 3 * page, page) == 0 && !owner[1] && owner[3] == 8);
    bindings.release(0, detach);
    assert(attaches == detaches);
}

static void verify_virgl_flights() {
    VirglFlights work;
    tunix_render_status a{}, b{};
    RenderTimeline first{&a}, second{&b};
    unsigned wakes_a = 0, wakes_b = 0;
    auto complete = [&](uint64_t fence, bool failed) {
        return work.complete(fence, failed, [&](uint64_t* word) {
            assert(word == &a.completed || word == &b.completed);
            ++(word == &a.completed ? wakes_a : wakes_b);
        });
    };
    a.wake_at = 5;
    b.wake_at = 12; // Loss wakes the waiter even short of its target.
    assert(work.prepare(3));
    size_t offset;
    assert(work.reserve(128, 40, offset) && !offset);
    assert(work.publish(99, first, 3, 40));
    assert(work.reserve(128, 48, offset) && offset == 40);
    assert(work.publish(100, second, 7, 88));
    assert(work.publish(101, first, 5, 112) && work.full());
    assert(!work.reserve(128, 16, offset));
    assert(complete(99, false));
    assert(work.reserve(128, 32, offset) && !offset); // Wrap into the retired prefix.
    assert(work.publish(102, second, 10, 32));
    assert(complete(101, false) && complete(102, true));
    assert(!complete(102, false) && !complete(98, false));
    assert(a.completed == 3 && !b.completed && work.pending() == 1);
    // A client can overwrite its copy, but the driver never trusts it.
    assert(!wakes_a && !wakes_b);
    a.completed = 42;
    assert(first.retired == 3 && complete(100, false));
    assert(!work.pending() && a.completed == 5 && b.completed == UINT64_MAX);
    assert(wakes_a == 1 && wakes_b == 1);
    a.wake_at = 0;
    assert(second.lost && second.retired == 10 && !first.lost);
    assert(work.reserve(128, 128, offset) && !offset);
    assert(work.publish(108, first, 8, 128) && complete(108, false));
    assert(first.retired == 8 && wakes_a == 1);

    // The producer may exit after receiving the leaf. Its private receipt
    // must cover earlier draws even when the device completes the blit first.
    SnapshotReceipt good{}, bad{};
    assert(work.publish(110, first, 9, 32, &good));
    RenderTimeline unrelated{};
    assert(!work.publish(111, unrelated, 10, 64, &good));
    assert(!unrelated.submitted);
    // A consumer released an unsampled frame. Completing the old write
    // must not signal the new one. A pinned leaf gets a different receipt.
    assert(work.publish(111, first, 10, 64, &good));
    assert(complete(110, false) && good.state == SnapshotResult::pending);
    assert(complete(111, false) && good.state == SnapshotResult::ready && !good.writer);
    assert(work.publish(112, first, 11, 64, &bad));
    assert(work.publish(113, first, 12, 96, &bad));
    assert(complete(113, false));
    a.completed = UINT64_MAX;
    assert(bad.state == SnapshotResult::pending && complete(112, true));
    assert(bad.state == SnapshotResult::failed && !bad.writer &&
           good.state == SnapshotResult::ready);
    assert(!work.pending() && first.lost && first.retired == 12);
}

static void verify_completion_deadline() {
    QueueNotification kick;
    unsigned bells = 0;
    auto ring = [&] { ++bells; };
    kick.flush(ring);
    assert(!bells);
    kick.request();
    kick.request();
    kick.flush([&] {
        ring();
        kick.request(); // A command published during the MMIO exit needs a new kick.
    });
    assert(bells == 1);
    kick.flush(ring);
    kick.flush(ring);
    assert(bells == 2);

    PresentationBurst burst;
    uint64_t time = 1;
    unsigned rearms = 0, reads = 0;
    auto deadline = [&] {
        return burst.deadline(
            [&] {
                ++reads;
                return time;
            },
            [&] { ++rearms; });
    };
    assert(deadline() == UINT64_MAX && !reads);
    assert(!burst.begin(time));
    burst.scanned(false);
    assert(deadline() == UINT64_MAX && !reads);
    assert(burst.begin(++time));
    burst.scanned(true);
    const auto first = deadline();
    assert(first == time + PresentationBurst::interval_ns);
    time = first - 1;
    assert(deadline() == first && !rearms);
    assert(burst.begin(time));
    burst.scanned(true); // Another scan can cover the first deadline.
    time = first;
    assert(deadline() > first && !rearms);
    time = deadline();
    assert(deadline() == UINT64_MAX && rearms == 1);
    assert(!burst.begin(time));
    assert(burst.begin(++time));
    burst.scanned(true);
    time = UINT64_MAX; // No clock. Stop deferring and return to interrupts.
    assert(deadline() == UINT64_MAX && rearms == 2);
    assert(!burst.begin(time) && !burst.begin(1));
}

static void check_viewer_sizes() {
    // The viewer uses 16:10. The CTA extension offers 720p twice at
    // different rates, 1080p, interlaced video and one 4K mode.
    uint8_t data[256]{};
    for (unsigned i = 1; i <= 6; ++i)
        data[i] = 255;
    data[18] = 1;
    data[19] = 4;
    data[21] = 48;
    data[22] = 30;
    data[126] = 1;
    uint8_t extension[] = {2, 3, 10, 0, 0x45, 4, 19, 16, 5, 97};
    __builtin_memcpy(data + 128, extension, sizeof(extension));
    for (unsigned i = 0; i < 127; ++i) {
        data[127] -= data[i];
        data[255] -= data[i + 128];
    }
    Viewer first, small, invalid;
    assert(first.prepare(1440, 900, data, sizeof(data), 1920 * 1080, 0));
    assert(first.width_mm == 480 && first.height_mm == 300 && first.identity);
    uint32_t w = 1440, h = 900, count;
    assert(first.select(0, w, h, count) == 1 && count == 3);
    auto timing = first.select(1, w, h, count);
    assert(w == 1280 && h == 720 && first.matches(timing, w, h));
    assert(!first.matches(timing, w, h + 1));
    // A custom current size adds an entry, while a selected size moves
    // to the front without appearing twice.
    assert(first.select(2, w, h, count) && count == 3 && w == 1920 && h == 1080);
    w = 1600;
    h = 1000;
    assert(first.select(1, w, h, count) && count == 4 && w == 1440 && h == 900);
    assert(!first.select(3, w, h, count));
    assert(small.prepare(w, h, data, sizeof(data), UINT64_MAX, 1500));
    assert(small.select(0, w, h, count) && count == 2);
    data[129] ^= 1;
    assert(invalid.prepare(w, h, data, sizeof(data), UINT64_MAX, 0));
    first.adopt(invalid);
    assert(!invalid.prepared() && first.select(0, w, h, count) && count == 1);
    assert(!first.matches(timing, 1280, 720));
}

int main() {
    check_viewer_sizes();
    verify_completion_deadline();
    verify_virgl_layout();
    verify_virgl_flights();
    verify_submission_size();
    verify_transfer_bindings();
    verify_render_names();
    verify_virgl_batch();
    SurfaceArena pool;
    SurfaceArena::Extent a, b, c;
    assert(pool.initialize(4096, 9 * 4096));
    assert(pool.reserve(1, 1, 1, a) && pool.reserve(65, 16, 1, b));
    assert(a.offset == 4096 && b.offset == 3 * 4096 && b.command_offset == 8192);
    assert(!pool.reserve(1024, 16, 1, c) && !pool.reserve(UINT32_MAX, UINT32_MAX, 1, c));
    const auto first_id = a.resource;
    assert(pool.release(a) && !pool.release(a) && pool.reserve(1, 1, 1, c));
    assert(c.offset == 4096 && c.resource != first_id);
    assert(pool.release(b) && pool.release(c));
    verify_prepare_failure();
    verify_damage();
    verify_lane_retirement();
    constexpr uint64_t fence = 0x123456789abcdef0;
    DisplayInfo response{};
    response.header = get_display_info(fence);
    assert(response.header.type == 0x0100 && response.header.flags == 1);
    response.header.type = 0x1101;
    response.outputs[15] = {0, 0, 1920, 1080, 1, 0};
    assert(valid_display_info(response, sizeof(response), 16, fence));
    assert(!valid_display_info(response, sizeof(response) - 1, 16, fence));
    assert(!valid_display_info(response, sizeof(response), 17, fence));
    assert(!valid_display_info(response, sizeof(response), 16, fence + 1));
    response.outputs[15].height = 0;
    assert(!valid_display_info(response, sizeof(response), 16, fence));
    response.outputs[15].enabled = 0;
    assert(valid_display_info(response, sizeof(response), 16, fence));
    response.header.type = 0x1200;
    assert(!valid_display_info(response, sizeof(response), 16, fence));
    tunix::display::Mode mode{1, 1920, 1080};
    Edid edid{};
    edid.header = request(0x1104, fence);
    edid.bytes = sizeof(edid.data);
    for (unsigned i = 1; i <= 6; ++i)
        edid.data[i] = 255;
    edid.data[126] = 1;
    edid.data[127] = 5;
    assert(edid_bytes(edid, sizeof(edid), fence) == 256);
    edid.data[130] = 1;
    assert(!edid_bytes(edid, sizeof(edid), fence));
    edid.data[130] = 0;
    assert(!edid_bytes(edid, sizeof(edid) - 1, fence));
    edid.bytes = 128;
    assert(!edid_bytes(edid, sizeof(edid), fence));
    Create create{};
    Attach attach{};
    assert(prepare_resource(mode, 7680, 8298496, 7, 0x140000000, 1, 2, create, attach));
    assert(create.resource == 7 && create.format == 2 && create.header.fence == 1);
    assert(attach.entries == 1 && attach.bytes == 8294400 && attach.iova == 0x140000000);
    assert(!prepare_resource(mode, 7680, 8294399, 7, 0, 1, 2, create, attach));
    assert(!prepare_resource(mode, 7680, 8294400, 7, UINT64_MAX, 1, 2, create, attach));
    auto ack = request(0x1100, fence);
    assert(ok(ack, sizeof(ack), fence));
    assert(!ok(ack, sizeof(ack) - 1, fence));
    assert(!ok(ack, sizeof(ack), fence - 1));
    Transfer command{};
    assert(transfer(mode, 7680, 8294400, 1, {1912, 1064, 8, 16}, fence, command));
    assert(command.offset == 7680u * 1064 + 1912u * 4 && command.rectangle.width == 8);
    assert(!transfer(mode, 8192, 8192u * 1080, 1, {0, 0, 1, 1}, fence, command));
    assert(!transfer(mode, 7680, 8294400, 1, {1919, 0, 2, 1}, fence, command));
}
