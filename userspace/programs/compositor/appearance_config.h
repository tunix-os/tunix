// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <tunix/appearance_style.h>

/** A desktop account owns one appearance overlay. The existing terminal and
 * decoration files remain the base configuration. */
enum appearance_theme {
    APPEARANCE_DEFAULT,
    APPEARANCE_MIDNIGHT,
    APPEARANCE_LIGHT,
    APPEARANCE_FOREST
};

static inline const char* appearance_theme_id(enum appearance_theme theme) {
    static const char* const ids[] = {"default", "midnight", "light", "forest"};
    return ids[(unsigned)theme < sizeof(ids) / sizeof(*ids) ? theme : APPEARANCE_DEFAULT];
}

static inline enum appearance_theme appearance_theme_from(const char* value) {
    for (unsigned i = APPEARANCE_MIDNIGHT; i <= APPEARANCE_FOREST; ++i)
        if (!strcmp(value, appearance_theme_id((enum appearance_theme)i)))
            return (enum appearance_theme)i;
    return APPEARANCE_DEFAULT;
}

static inline int appearance_path(char* path, size_t capacity) {
    const char* config = getenv("XDG_CONFIG_HOME");
    const char* home = getenv("HOME");
    int length = config && *config == '/'
                     ? snprintf(path, capacity, "%s/tunix-desktop/appearance.conf", config)
                 : home && *home == '/'
                     ? snprintf(path, capacity, "%s/.config/tunix-desktop/appearance.conf", home)
                     : -1;
    return length >= 0 && (size_t)length < capacity;
}

typedef void (*appearance_assignment)(void*, const char*, const char*);

/** Split text settings consistently across the application and its consumers. */
static inline void appearance_read(const char* path, const char* prefix,
                                   appearance_assignment apply, void* state) {
    FILE* file = fopen(path, "r");
    if (!file)
        return;
    char* line = NULL;
    size_t capacity = 0;
    const size_t prefix_size = strlen(prefix);
    while (getline(&line, &capacity, file) >= 0) {
        char* key = line + strspn(line, " \t");
        char* equals = strchr(key, '=');
        if (*key == '#' || !equals)
            continue;
        char* end = equals;
        while (end > key && strchr(" \t", end[-1]))
            --end;
        *end = 0;
        if (strncmp(key, prefix, prefix_size))
            continue;
        char* value = equals + 1 + strspn(equals + 1, " \t");
        end = value + strlen(value);
        while (end > value && strchr(" \t\r\n", end[-1]))
            *--end = 0;
        apply(state, key + prefix_size, value);
    }
    free(line);
    fclose(file);
}

/** Parse exactly six hexadecimal digits, including black. */
static inline int appearance_rgb(const char* text, uint32_t* rgb) {
    if (*text != '#' || strlen(text) != 7 || strspn(text + 1, "0123456789ABCDEFabcdef") != 6)
        return 0;
    *rgb = (uint32_t)strtoul(text + 1, NULL, 16);
    return 1;
}

struct appearance_themes {
    enum appearance_theme panel, frame;
    enum appearance_frame_style style;
    uint32_t accent;
    int big_terminal, shadows, reduced_motion;
    char cursor_theme[NAME_MAX + 1]; // One icon directory component.
};

static inline struct appearance_themes appearance_defaults(void) {
    struct appearance_themes defaults = {
        APPEARANCE_DEFAULT, APPEARANCE_DEFAULT, APPEARANCE_TRACE, TU_APPEARANCE_ACCENT, 1, 1, 0, "",
    };
    return defaults;
}

static inline void appearance_set_theme(void* state, const char* key, const char* value) {
    struct appearance_themes* themes = (struct appearance_themes*)state;
    if (!strcmp(key, "cursor_theme")) {
        if (*value && !strchr(value, '/') && strcmp(value, ".") && strcmp(value, "..") &&
            strlen(value) < sizeof(themes->cursor_theme))
            strcpy(themes->cursor_theme, value);
    } else if (!strcmp(key, "big_terminal"))
        themes->big_terminal = strcmp(value, "off") && strcmp(value, "0");
    else if (!strcmp(key, "shadows"))
        themes->shadows = strcmp(value, "off") && strcmp(value, "0");
    else if (!strcmp(key, "reduced_motion"))
        themes->reduced_motion = !strcmp(value, "on") || !strcmp(value, "1");
    else if (!strcmp(key, "waybar"))
        themes->panel = appearance_theme_from(value);
    else if (!strcmp(key, "decorations"))
        themes->frame = appearance_theme_from(value);
    else if (!strcmp(key, "frame_style")) {
        if (!strcmp(value, "classic"))
            themes->style = APPEARANCE_CLASSIC;
        else if (!strcmp(value, "trace"))
            themes->style = APPEARANCE_TRACE;
        else if (!strcmp(value, "vector"))
            themes->style = APPEARANCE_VECTOR;
    } else if (!strcmp(key, "accent"))
        appearance_rgb(value, &themes->accent);
}

static inline struct appearance_themes appearance_get_themes(void) {
    struct appearance_themes themes = appearance_defaults();
    char path[PATH_MAX];
    if (appearance_path(path, sizeof(path)))
        appearance_read(path, "", appearance_set_theme, &themes);
    return themes;
}
