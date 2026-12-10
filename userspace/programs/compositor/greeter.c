/* A single-surface prelogin compositor. It has no client listener or account
 * directory. Only the inherited login worker can request a dialog. */
#include <errno.h>
#include <poll.h>
#include <stdbool.h>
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

static void text(struct tunix_pixel_output *out, unsigned x, unsigned y, const char *s) {
    for (; *s && x + 8 <= out->width; ++s, x += 8) {
        unsigned code = (unsigned char)*s;
        const uint8_t *glyph = font8x8_basic[code < 128 ? code : '?'];
        for (unsigned row = 0; row < 16 && y + row < out->height; ++row) {
            uint32_t *pixels = out->pixels + (size_t)(y + row) * (out->stride / 4) + x;
            for (unsigned col = 0; col < 8; ++col)
                if (glyph[row / 2] & (1u << col))
                    pixels[col] = config.greeter_fg;
        }
    }
}

static bool draw(struct tunix_pixel_output *out, const char *label, const char *value,
                 const char *notice, bool initial) {
    struct tunix_display_damage area = {0, 0, out->width,
                                        initial || out->height < 32 ? out->height : 32};
    for (unsigned y = 0; y < area.height; ++y) {
        uint32_t *row = out->pixels + (size_t)y * (out->stride / 4);
        for (unsigned x = 0; x < out->width; ++x)
            row[x] = config.greeter_bg;
    }
    text(out, 0, 16, notice);
    text(out, 0, 0, label);
    const size_t offset = strlen(label) * 8;
    if (offset < out->width)
        text(out, offset, 0, value);
    const size_t cursor = offset + strlen(value) * 8;
    if (*label && cursor + 8 <= out->width && out->height >= 16)
        for (unsigned col = 0; col < 8; ++col)
            out->pixels[(size_t)15 * (out->stride / 4) + cursor + col] = config.greeter_fg;
    return !tunix_display_present(out, &area, 1);
}

static int conversation(struct tunix_pixel_output *out, int seat, struct xkb_keymap *map) {
    struct xkb_state *keys = xkb_state_new(map);
    struct tunix_greeter_prompt prompt = {0};
    char value[TUNIX_USER_PASSWORD] = {0};
    char notice[sizeof(prompt.label)] = {0};
    size_t used = 0;
    int result = 1;
    while (keys) {
        struct pollfd fds[] = {{3, POLLIN, 0}, {4, POLLIN, 0}, {seat, POLLIN, 0}};
        if (poll(fds, 3, -1) < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (fds[0].revents) break; /* Policy retirement or switch back to text. */
        if (fds[1].revents) {
            ssize_t n = recv(4, &prompt, sizeof(prompt), MSG_TRUNC);
            if (n == 1 && *(unsigned char *)&prompt == TU_GREETER_FINISH) {
                result = 0;
                break;
            }
            if (n == sizeof(prompt) && prompt.operation == TU_GREETER_NOTICE &&
                memchr(prompt.label, 0, sizeof(prompt.label))) {
                memcpy(notice, prompt.label, sizeof(notice));
                prompt.capacity = 0;
                continue;
            }
            if (n != sizeof(prompt) || (prompt.operation != TU_GREETER_PROMPT &&
                prompt.operation != TU_GREETER_SECRET) || !prompt.capacity ||
                prompt.capacity > sizeof(value) || !memchr(prompt.label, 0, sizeof(prompt.label)) ||
                !draw(out, prompt.label, "", notice, false))
                break;
        }
        if (!fds[2].revents) continue;
        struct tunix_seat_event events[TU_SEAT_PACKET_EVENTS];
        ssize_t n = recv(seat, events, sizeof(events), MSG_TRUNC);
        if (n <= 0 || (size_t)n > sizeof(events) || n % sizeof(events[0])) break;
        for (size_t i = 0; i < (size_t)n / sizeof(events[0]); ++i) {
            struct tunix_seat_event e = events[i];
            if (e.kind == TU_SEAT_RESET) {
                xkb_state_unref(keys);
                keys = xkb_state_new(map);
                if (!keys) goto done;
                continue;
            }
            if (e.kind != TU_SEAT_KEY || e.a < 0) continue;
            xkb_keycode_t code = (unsigned)e.a + 8;
            xkb_state_update_key(keys, code, e.b ? XKB_KEY_DOWN : XKB_KEY_UP);
            if (!e.b || !prompt.capacity) continue;
            xkb_keysym_t sym = xkb_state_key_get_one_sym(keys, code);
            if (sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter) {
                if (send(4, value, used+1, MSG_NOSIGNAL) != (ssize_t)used+1) goto done;
                explicit_bzero(value, sizeof(value));
                used = 0;
                prompt.capacity = 0;
            } else if (sym == XKB_KEY_BackSpace) {
                if (used) {
                    do { --used; } while (used && ((unsigned char)value[used] & 0xc0) == 0x80);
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
            if (prompt.operation != TU_GREETER_SECRET && !draw(out, prompt.label, value, notice, false))
                goto done;
        }
    }
done:
    explicit_bzero(value, sizeof(value));
    if (keys) xkb_state_unref(keys);
    return result;
}

int main(void) {
    tvvt_defaults(&config);
    tvvt_read(&config, "/etc/tvvt.conf", true);
    struct xkb_context *context = xkb_context_new(XKB_CONTEXT_NO_ENVIRONMENT_NAMES);
    if (!context) return 1;
    struct xkb_keymap *map = xkb_keymap_new_from_names(context, NULL, XKB_KEYMAP_COMPILE_NO_FLAGS);
    xkb_context_unref(context);
    int grants[2];
    struct tunix_pixel_output out = {0};
    if (!map || send(3, "e", 1, MSG_NOSIGNAL) != 1 ||
        recv(3, grants, sizeof(grants), MSG_TRUNC) != sizeof(grants) ||
        tunix_display_begin(grants[0], TU_DISPLAY_CONNECTED_OUTPUT, &out))
        return 1;
    close(grants[0]);
    int status = 1;
    if (draw(&out, "", "", "", true) && send(3, "r", 1, MSG_NOSIGNAL) == 1)
        status = conversation(&out, grants[1], map);
    xkb_keymap_unref(map);
    close(grants[1]);
    return tunix_display_end(&out) ? 1 : status;
}
