#pragma once

#include <errno.h>
#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <tunix/terminal_cursor.h>

struct tvvt_config {
    uint32_t colors[256];
    uint32_t greeter_fg, greeter_bg;
    char font[PATH_MAX], fallback[PATH_MAX], emoji[PATH_MAX];
    unsigned pixels, cursor;
    bool blink;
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
    config->pixels = 13;
    config->cursor = TU_CURSOR_UNDERLINE;
    config->blink = true;
    config->history_bytes = 8 * 1024 * 1024;
}

static inline bool tvvt_number(const char* str, int base, unsigned long maximum, unsigned long* value) {
    char* end;
    if (!str[0] || str[0] == '-' || str[0] == '+')
        return false;
    errno = 0;
    *value = strtoul(str, &end, base);
    return !errno && !*end && *value <= maximum;
}

static inline bool tvvt_color(const char* str, uint32_t* color) {
    unsigned long value;
    if (str[0] != '#' || strlen(str) != 7 || !tvvt_number(str + 1, 16, 0xffffff, &value))
        return false;
    *color = value;
    return true;
}

/** A malformed assignment leaves its previous value in place. System-only
 * fields are consumed by the private prelogin UI. */
static inline void tvvt_read(struct tvvt_config* config, const char* path, bool system) {
    FILE* file = fopen(path, "r");
    if (!file)
        return;
    char* line = NULL;
    size_t capacity = 0;
    while (getline(&line, &capacity, file) >= 0) {
        char* name = line + strspn(line, " \t");
        if (*name == '#')
            continue;
        char* value = strchr(name, '=');
        if (!value)
            continue;
        char* name_end = value++;
        while (name_end > name && (name_end[-1] == ' ' || name_end[-1] == '\t'))
            --name_end;
        *name_end = 0;
        value += strspn(value, " \t");
        size_t n = strlen(value);
        while (n && strchr(" \t\r\n", value[n - 1]))
            value[--n] = 0;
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
    }
    free(line);
    fclose(file);
}
