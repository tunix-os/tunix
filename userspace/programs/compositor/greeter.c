// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

/* Native credential entry for login and lock recovery. Only the inherited
 * dialog channel can request input. No Wayland listener or account scope. */
#include <errno.h>
#include <poll.h>
#include <stdbool.h>
#include <stdlib.h>
#include <tunix/display_metadata.h>
#include <string.h>
#include <sys/socket.h>
#include <tunix/display_inventory.h>
#include <tunix/display_selection.h>
#include <tunix/font8x8.h>
#include <tunix/greeter.h>
#include <tunix/seat.h>
#include <tunix/user_service.h>
#include <unistd.h>
#include <xkbcommon/xkbcommon.h>
#include "tvvt_config.h"

static struct tvvt_config config;
static struct tunix_lock_request style;

static void text(struct tunix_pixel_output* out, unsigned x, unsigned y, const char* s,
                 uint32_t fg) {
    for (; *s && x + 8 <= out->width; ++s, x += 8) {
        unsigned code = (unsigned char)*s;
        const uint8_t* glyph = font8x8_basic[code < 128 ? code : '?'];
        for (unsigned row = 0; row < 16 && y + row < out->height; ++row) {
            uint32_t* pixels = out->pixels + (size_t)(y + row) * (out->stride / 4) + x;
            for (unsigned col = 0; col < 8; ++col)
                if (glyph[row / 2] & (1u << col))
                    pixels[col] = fg;
        }
    }
}

static bool draw(struct tunix_pixel_output* out, const char* label, const char* value,
                 const char* notice, bool initial) {
    struct tunix_display_damage area = {0, 0, out->width,
                                        initial || out->height < 32 ? out->height : 32};
    for (unsigned y = 0; y < area.height; ++y) {
        uint32_t* row = out->pixels + (size_t)y * (out->stride / 4);
        for (unsigned x = 0; x < out->width; ++x)
            row[x] = config.greeter_bg;
    }
    // A private shell can select a layout and accent. Only native text
    // and native contrast pairs ever render inside the password field.
    unsigned left = 0, top = 0;
    uint32_t foreground = config.greeter_fg;
    if (style.layout != TU_LOCK_CONSOLE && *label) {
        const unsigned padding = 16;
        const unsigned characters = strlen(label) > strlen(notice) ? strlen(label) : strlen(notice);
        const unsigned width = (characters + 2) * 8 + 2 * padding;
        const unsigned height = 32 + 2 * padding;
        if (width <= out->width && height <= out->height) {
            unsigned x = (out->width - width) / 2, y = (out->height - height) / 2;
            uint32_t fill = style.layout == TU_LOCK_LIGHT ? 0xe8edf5 : 0x122035;
            foreground = style.layout == TU_LOCK_LIGHT ? 0x132538 : 0xffffff;
            // Clear a previous notice even when the card changes width.
            area.height = out->height;
            for (unsigned row = y; row < y + height; ++row) {
                uint32_t* dst = out->pixels + (size_t)row * (out->stride / 4);
                for (unsigned col = 0; col < out->width; ++col)
                    dst[col] = col < x || col >= x + width ? config.greeter_bg
                               : row < y + 3               ? style.accent
                                                           : fill;
            }
            left = x + padding;
            top = y + padding;
        }
    }
    text(out, left, top + 16, notice, foreground);
    text(out, left, top, label, foreground);
    const size_t offset = left + strlen(label) * 8;
    if (offset < out->width)
        text(out, offset, top, value, foreground);
    const size_t cursor = offset + strlen(value) * 8;
    if (*label && cursor + 8 <= out->width && out->height >= top + 16)
        for (unsigned col = 0; col < 8; ++col)
            out->pixels[(size_t)(top + 15) * (out->stride / 4) + cursor + col] = foreground;
    return !tunix_display_present(out, &area, 1);
}

// Hold a blank front on every authorized output and show credentials on
// one live viewer. The signed supervisor is the only source of the scope.
struct Covers {
    int scope, monitor;
    uint64_t revision;
    unsigned count;
    struct tunix_pixel_output *heads, *prompt;
};

static bool withdraw(struct Covers* covers) {
    bool retired = true;
    while (covers->count)
        if (tunix_display_end(&covers->heads[--covers->count]))
            retired = false;
    free(covers->heads);
    covers->heads = covers->prompt = NULL;
    return retired;
}

#pragma weak tunix_display_watch_outputs

static bool cover(struct Covers* covers) {
    struct tunix_display_inventory* inventory = tunix_display_snapshot(covers->scope);
    if (!inventory || !inventory->count) {
        free(inventory);
        return false;
    }
    const struct tunix_display_connector* connectors = (const void*)(inventory + 1);
    covers->heads = calloc(inventory->count, sizeof(*covers->heads));
    struct tunix_display_metadata primary = {0};
    bool ready =
        covers->heads && !tunix_display_begin_output(covers->scope, TU_DISPLAY_CONNECTED_OUTPUT,
                                                     covers->heads, &primary);
    if (ready) {
        ++covers->count;
        covers->revision = primary.revision;
        covers->prompt = covers->heads;
        ready = (!primary.revision || primary.provider == inventory->provider) &&
                draw(covers->heads, "", "", "", true);
        for (unsigned i = 0; i < inventory->count; ++i) {
            unsigned flags = connectors[i].enabled;
            if ((flags & TU_DISPLAY_SEAT_OUTPUT) && (flags & TU_DISPLAY_DETACHED))
                covers->prompt = NULL;
        }
    }
    for (unsigned i = 0; ready && i < inventory->count; ++i) {
        unsigned flags = connectors[i].enabled;
        if (!(flags & TU_DISPLAY_SEAT_MEMBER) ||
            (flags & (TU_DISPLAY_SEAT_OUTPUT | TU_DISPLAY_DETACHED)))
            continue;
        struct tunix_display_metadata meta = {0};
        if (covers->count >= inventory->count ||
            tunix_display_begin_output(covers->scope, i, &covers->heads[covers->count], &meta)) {
            ready = false;
            break;
        }
        struct tunix_pixel_output* head = &covers->heads[covers->count++];
        ready = meta.provider == primary.provider && meta.revision == primary.revision &&
                draw(head, "", "", "", true);
        if (!covers->prompt)
            covers->prompt = head;
    }
    free(inventory);
    if (ready && covers->monitor < 0 && (primary.flags & TU_DISPLAY_REPORTS_CHANGES) &&
        tunix_display_watch_outputs) {
        covers->monitor =
            tunix_display_watch_outputs(covers->scope, primary.provider, primary.revision);
        ready = covers->monitor >= 0;
    }
    return ready;
}

static bool refresh(struct Covers* covers, bool* changed) {
    struct tunix_display_notice notice;
    if (recv(covers->monitor, &notice, sizeof(notice), MSG_TRUNC) != sizeof(notice) ||
        notice.version != TU_DISPLAY_WATCH_OUTPUTS || notice.error || !notice.revision)
        return false;
    *changed = notice.revision != covers->revision;
    if (*changed && (!withdraw(covers) || !cover(covers) || covers->revision != notice.revision))
        return false;
    return send(covers->monitor, &notice, sizeof(notice), MSG_NOSIGNAL) == sizeof(notice);
}

static int conversation(struct Covers* covers, int seat, struct xkb_keymap* map) {
    struct xkb_state* keys = xkb_state_new(map);
    struct tunix_greeter_prompt prompt = {0};
    char value[TUNIX_USER_PASSWORD] = {0};
    char notice[sizeof(prompt.label)] = {0};
    size_t used = 0;
    int result = 1;
    while (keys) {
        struct pollfd fds[] = {
            {3, POLLIN, 0}, {4, POLLIN, 0}, {seat, POLLIN, 0}, {covers->monitor, POLLIN, 0}};
        if (poll(fds, sizeof(fds) / sizeof(*fds), -1) < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
        if (fds[0].revents)
            break; /* Policy retirement or switch back to text. */
        if (fds[3].revents) {
            bool changed;
            if (!refresh(covers, &changed))
                break;
            if (changed) {
                // A typed secret belongs to one visible prompt. Discard it
                // across a change of output and never echo it on the new one.
                explicit_bzero(value, sizeof(value));
                used = 0;
                if (prompt.capacity && covers->prompt &&
                    !draw(covers->prompt, prompt.label, "", notice, false))
                    break;
            }
        }
        struct tunix_pixel_output* out = covers->prompt;
        if (fds[1].revents) {
            ssize_t n = recv(4, &prompt, sizeof(prompt), MSG_TRUNC);
            if (n == 1 && *(unsigned char*)&prompt == TU_GREETER_FINISH) {
                result = 0;
                break;
            }
            if (n == sizeof(style) && prompt.operation == 'L') {
                memcpy(&style, &prompt, sizeof(style));
                if (!tunix_lock_style_valid(&style))
                    break;
                memset(&prompt, 0, sizeof(prompt));
                continue;
            }
            if (n == sizeof(prompt) && prompt.operation == TU_GREETER_NOTICE &&
                memchr(prompt.label, 0, sizeof(prompt.label))) {
                memcpy(notice, prompt.label, sizeof(notice));
                prompt.capacity = 0;
                continue;
            }
            if (n != sizeof(prompt) ||
                (prompt.operation != TU_GREETER_PROMPT && prompt.operation != TU_GREETER_SECRET) ||
                !prompt.capacity || prompt.capacity > sizeof(value) ||
                !memchr(prompt.label, 0, sizeof(prompt.label)) ||
                (out && !draw(out, prompt.label, "", notice, false)))
                break;
        }
        if (!fds[2].revents)
            continue;
        struct tunix_seat_event events[TU_SEAT_PACKET_EVENTS];
        ssize_t n = recv(seat, events, sizeof(events), MSG_TRUNC);
        if (n <= 0 || (size_t)n > sizeof(events) || n % sizeof(events[0]))
            break;
        for (size_t i = 0; i < (size_t)n / sizeof(events[0]); ++i) {
            struct tunix_seat_event e = events[i];
            if (e.kind == TU_SEAT_RESET) {
                xkb_state_unref(keys);
                keys = xkb_state_new(map);
                if (!keys)
                    goto done;
                continue;
            }
            if (e.kind != TU_SEAT_KEY || e.a < 0)
                continue;
            xkb_keycode_t code = (unsigned)e.a + 8;
            xkb_state_update_key(keys, code, e.b ? XKB_KEY_DOWN : XKB_KEY_UP);
            if (!e.b || !prompt.capacity || !out)
                continue;
            xkb_keysym_t sym = xkb_state_key_get_one_sym(keys, code);
            if (sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter) {
                if (send(4, value, used + 1, MSG_NOSIGNAL) != (ssize_t)used + 1)
                    goto done;
                explicit_bzero(value, sizeof(value));
                used = 0;
                prompt.capacity = 0;
            } else if (sym == XKB_KEY_BackSpace) {
                if (used) {
                    do {
                        --used;
                    } while (used && ((unsigned char)value[used] & 0xc0) == 0x80);
                    value[used] = 0;
                }
            } else {
                char bytes[8] = {0};
                int count = xkb_state_key_get_utf8(keys, code, bytes, sizeof(bytes));
                if (count > 0 && (size_t)count < sizeof(bytes) && (unsigned char)bytes[0] >= 32 &&
                    used + count < prompt.capacity) {
                    memcpy(value + used, bytes, count);
                    used += count;
                    value[used] = 0;
                }
                explicit_bzero(bytes, sizeof(bytes));
            }
            if (prompt.operation != TU_GREETER_SECRET &&
                !draw(out, prompt.label, value, notice, false))
                goto done;
        }
    }
done:
    explicit_bzero(value, sizeof(value));
    if (keys)
        xkb_state_unref(keys);
    return result;
}

int main(void) {
    tvvt_defaults(&config);
    tvvt_read(&config, "/etc/tvvt.conf", true);
    struct xkb_context* context = xkb_context_new(XKB_CONTEXT_NO_ENVIRONMENT_NAMES);
    if (!context)
        return 1;
    struct xkb_keymap* map = xkb_keymap_new_from_names(context, NULL, XKB_KEYMAP_COMPILE_NO_FLAGS);
    xkb_context_unref(context);
    int grants[2];
    if (!map || send(3, "e", 1, MSG_NOSIGNAL) != 1 ||
        recv(3, grants, sizeof(grants), MSG_TRUNC) != sizeof(grants))
        return 1;

    struct Covers covers = {.scope = grants[0], .monitor = -1};
    bool ready = cover(&covers);
    if (ready && covers.monitor >= 0) {
        // Account for a hotplug in the gap between the previous owner's
        // retirement and our own acquisition before acknowledging coverage.
        struct pollfd watch = {covers.monitor, POLLIN, 0};
        bool changed;
        ready = poll(&watch, 1, 3000) == 1 && refresh(&covers, &changed);
    }
    int status = 1;
    if (ready && send(3, "r", 1, MSG_NOSIGNAL) == 1)
        status = conversation(&covers, grants[1], map);
    xkb_keymap_unref(map);
    close(grants[1]);
    if (covers.monitor >= 0)
        close(covers.monitor);
    close(covers.scope);
    return withdraw(&covers) ? status : 1;
}
