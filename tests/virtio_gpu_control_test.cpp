// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "userspace/services/display/virtio/virgl_batch.hpp"
#include "userspace/services/display/virtio/presentation.hpp"
#include "userspace/services/display/virtio/surface_arena.hpp"
#include "userspace/services/display/virtio/render_commands.hpp"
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
    uint32_t global_create[]{49};
    assert(!check(global_create));
    uint32_t indirect[21]{(20u << 16) | 8u};
    assert(!check(indirect));
}

int main() {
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
