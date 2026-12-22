// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once

#include <errno.h>
#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <tunix/terminal_cursor.h>
#include "appearance_config.h"

enum tvvt_antialias { TVVT_AA_GRAY, TVVT_AA_MONO, TVVT_AA_RGB, TVVT_AA_BGR };

static inline const char* tvvt_antialias_id(enum tvvt_antialias mode) {
    static const char* const ids[] = {"gray", "mono", "rgb", "bgr"};
    return ids[(unsigned)mode < sizeof(ids) / sizeof(*ids) ? mode : TVVT_AA_GRAY];
}

struct tvvt_config {
    uint32_t colors[256];
    uint32_t greeter_fg, greeter_bg;
    char font[PATH_MAX], fallback[PATH_MAX], emoji[PATH_MAX];
    unsigned pixels, cursor;
    bool blink, bold, bold_bright;
    enum tvvt_antialias antialias;
    size_t history_bytes;
};

static inline void tvvt_defaults(struct tvvt_config* config) {
    static const uint32_t colors[] = {
        0x000000, 0xaa0000, 0x00aa00, 0xaa5500, 0x0000aa, 0xaa00aa, 0x00aaaa, 0xaaaaaa,
        0x555555, 0xff5555, 0x55ff55, 0xffff55, 0x5555ff, 0xff55ff, 0x55ffff, 0xffffff,
    };
    memcpy(config->colors, colors, sizeof(colors));
    static const unsigned level[] = {0, 95, 135, 175, 215, 255};
    for (unsigned i = 16; i < 232; ++i) {
        const unsigned cube = i - 16;
        config->colors[i] = (level[cube / 36] << 16) | (level[cube / 6 % 6] << 8) | level[cube % 6];
    }
    for (unsigned i = 232; i < 256; ++i)
        config->colors[i] = (8 + 10 * (i - 232)) * 0x010101;

    config->greeter_fg = 0xffffff;
    config->greeter_bg = 0;
    strcpy(config->font, "/usr/share/fonts/truetype/firacode/FiraCode-Regular.ttf");
    strcpy(config->fallback, "/usr/share/fonts/opentype/unifont/unifont.otf");
    strcpy(config->emoji, "/usr/share/fonts/truetype/noto/NotoColorEmoji.ttf");
    config->pixels = 16;
    config->cursor = TU_CURSOR_UNDERLINE;
    config->blink = true;
    config->bold = false;
    config->bold_bright = true;
    config->antialias = TVVT_AA_RGB;
    config->history_bytes = 8 * 1024 * 1024;
}

static inline bool tvvt_number(const char* str, int base, unsigned long maximum,
                               unsigned long* value) {
    char* end;
    if (!str[0] || str[0] == '-' || str[0] == '+')
        return false;
    errno = 0;
    *value = strtoul(str, &end, base);
    return !errno && !*end && *value <= maximum;
}

static inline bool tvvt_color(const char* str, uint32_t* color) {
    return appearance_rgb(str, color);
}

/** A malformed assignment leaves its previous value in place. */
static inline void tvvt_value(struct tvvt_config* config, const char* name, const char* value,
                              bool system) {
    const size_t n = strlen(value);
    unsigned long number;
    if (!strcmp(name, "foreground"))
        tvvt_color(value, &config->colors[7]);
    else if (!strcmp(name, "background"))
        tvvt_color(value, &config->colors[0]);
    else if (!strncmp(name, "color", 5) && tvvt_number(name + 5, 10, 255, &number))
        tvvt_color(value, &config->colors[number]);
    else if (system && !strcmp(name, "greeter_foreground"))
        tvvt_color(value, &config->greeter_fg);
    else if (system && !strcmp(name, "greeter_background"))
        tvvt_color(value, &config->greeter_bg);
    else if (!strcmp(name, "font") && value[0] == '/' && n < sizeof(config->font))
        strcpy(config->font, value);
    else if (!strcmp(name, "fallback") && (!n || value[0] == '/') && n < sizeof(config->fallback))
        strcpy(config->fallback, value);
    else if (!strcmp(name, "emoji_font") && (!n || value[0] == '/') && n < sizeof(config->emoji))
        strcpy(config->emoji, value);
    else if (!strcmp(name, "pixels") && tvvt_number(value, 10, USHRT_MAX, &number) && number >= 4)
        config->pixels = number;
    else if (!strcmp(name, "history_bytes") && tvvt_number(value, 10, SIZE_MAX, &number))
        config->history_bytes = number;
    else if (!strcmp(name, "cursor")) {
        if (!strcmp(value, "underline"))
            config->cursor = TU_CURSOR_UNDERLINE;
        else if (!strcmp(value, "bar"))
            config->cursor = TU_CURSOR_BAR;
        else if (!strcmp(value, "block"))
            config->cursor = TU_CURSOR_BLOCK;
    } else if (!strcmp(name, "blink") && tvvt_number(value, 10, 1, &number))
        config->blink = number;
    else if (!strcmp(name, "bold") && tvvt_number(value, 10, 1, &number))
        config->bold = number;
    else if (!strcmp(name, "bold_bright") && tvvt_number(value, 10, 1, &number))
        config->bold_bright = number;
    else if (!strcmp(name, "antialias")) {
        for (unsigned mode = TVVT_AA_GRAY; mode <= TVVT_AA_BGR; ++mode)
            if (!strcmp(value, tvvt_antialias_id((enum tvvt_antialias)mode)))
                config->antialias = (enum tvvt_antialias)mode;
    }
}

static inline void tvvt_system_value(void* config, const char* name, const char* value) {
    tvvt_value((struct tvvt_config*)config, name, value, true);
}

static inline void tvvt_account_value(void* config, const char* name, const char* value) {
    tvvt_value((struct tvvt_config*)config, name, value, false);
}

static inline void tvvt_read(struct tvvt_config* config, const char* path, bool system) {
    appearance_read(path, "", system ? tvvt_system_value : tvvt_account_value, config);
}

static inline void tvvt_load(struct tvvt_config* config) {
    tvvt_defaults(config);
    tvvt_read(config, "/etc/tvvt.conf", true);
    char path[PATH_MAX];
    const char* home = getenv("HOME");
    if (home) {
        const int length = snprintf(path, sizeof(path), "%s/.config/tvvt/config", home);
        if (length >= 0 && (size_t)length < sizeof(path))
            tvvt_read(config, path, false);
    }
    if (appearance_path(path, sizeof(path)))
        appearance_read(path, "terminal.", tvvt_account_value, config);
}
