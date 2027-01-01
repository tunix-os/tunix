// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "desktop.h"
#include <wlr/render/pass.h>
#include <wlr/render/wlr_texture.h>
#include <wlr/util/transform.h>

// Render the complete source, including its software cursor. All dimensions
// below are scanout pixels. Only the relative rotations matter, even when the
// primary has a fractional scale. Equal aspect ratios need no black bars.
static bool paint(struct Output* target, struct wlr_texture* texture,
                  enum wl_output_transform from) {
    struct wlr_output* wlr = target->standby;
    enum wl_output_transform rotation =
        wlr_output_transform_compose(wlr_output_transform_invert(from), wlr->transform);
    int64_t sw = (rotation & 1) ? texture->height : texture->width;
    int64_t sh = (rotation & 1) ? texture->width : texture->height;
    int w = wlr->width, h = wlr->height;
    if (sw * h > sh * w)
        h = (w * sh + sw / 2) / sw;
    else
        w = (h * sw + sh / 2) / sh;
    if (!w || !h)
        return false;

    if (target->native)
        native_begin_frame(target->native, false, false);
    struct wlr_output_state state;
    wlr_output_state_init(&state);
    struct wlr_render_pass* pass = wlr_output_begin_render_pass(wlr, &state, NULL);
    bool ok = false;
    if (pass) {
        if (w != wlr->width || h != wlr->height)
            wlr_render_pass_add_rect(pass, &(struct wlr_render_rect_options){
                                               .box = {0, 0, wlr->width, wlr->height},
                                               .color = {0, 0, 0, 1},
                                               .blend_mode = WLR_RENDER_BLEND_MODE_NONE,
                                           });
        wlr_render_pass_add_texture(
            pass, &(struct wlr_render_texture_options){
                      .texture = texture,
                      .dst_box = {(wlr->width - w) / 2, (wlr->height - h) / 2, w, h},
                      .filter_mode = WLR_SCALE_FILTER_BILINEAR,
                      .blend_mode = WLR_RENDER_BLEND_MODE_NONE,
                      .transform = rotation,
                  });
        ok = wlr_render_pass_submit(pass) && wlr_output_commit_state(wlr, &state);
    }
    wlr_output_state_finish(&state);
    return ok;
}

// Coalesce intermediate frames on slower heads. Do not hold on to the
// primary's swapchain or wait for a different output's refresh interval.
void mirror_ready(struct Output* output) {
    struct Output* primary = output->desktop->primary;
    if (output->mirror_waiting && output->standby && !output->standby->frame_pending && primary &&
        primary->scene && !output->desktop->draining) {
        output->mirror_waiting = false;
        wlr_damage_ring_add_whole(&primary->scene->damage_ring);
        wlr_output_schedule_frame(primary->wlr);
    }
}

bool mirror_frame(struct Output* source, struct wlr_buffer* buffer) {
    struct Desktop* desktop = source->desktop;
    if (!buffer || !desktop->has_mirrors || source != desktop->primary)
        return true;
    struct wlr_texture* texture = NULL;
    bool ok = true;
    struct Output* target;
    wl_list_for_each(target, &desktop->outputs, link) {
        if (!target->mirror || !target->standby || !target->standby->enabled)
            continue;
        if (target->standby->frame_pending ||
            (target->native && native_frame_pending(target->native))) {
            target->mirror_waiting = true;
            continue;
        }
        if (!texture)
            texture = wlr_texture_from_buffer(desktop->renderer, buffer);
        if (!texture || !paint(target, texture, source->wlr->transform)) {
            ok = false;
            break;
        }
        target->mirror_waiting = false;
    }
    if (texture)
        wlr_texture_destroy(texture);
    return ok;
}

bool present_scene(struct Output* output) {
    if (!output->desktop->has_mirrors || output != output->desktop->primary)
        return wlr_scene_output_commit(output->scene, NULL);

    // The renderer needs a readable primary. Direct scanout remains available
    // on every independent output, including this one when mirroring ends.
    struct wlr_output_state state;
    wlr_output_state_init(&state);
    wlr_output_lock_attach_render(output->wlr, true);
    bool ok = wlr_scene_output_build_state(output->scene, &state, NULL);
    wlr_output_lock_attach_render(output->wlr, false);
    if (ok)
        ok = mirror_frame(output, state.buffer) && wlr_output_commit_state(output->wlr, &state);
    wlr_output_state_finish(&state);
    if (!ok) {
        wlr_damage_ring_add_whole(&output->scene->damage_ring);
        cancel_monitor_preview(output->desktop);
    }
    return ok;
}
