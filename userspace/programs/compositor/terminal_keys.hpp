// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include "appearance_config.h"
#include <strings.h>
#include <string.h>
#include <stdlib.h>
#include <xkbcommon/xkbcommon.h>

namespace tvvt {
enum Modifier : unsigned { Shift = 1, Ctrl = 2, Alt = 4, Super = 8 };

struct Chord {
    unsigned modifiers{};
    xkb_keysym_t symbol{};
    bool operator==(const Chord&) const = default;

    /// Accept the same unshifted XKB names as tvvt-wc. A zero symbol never matches.
    static Chord parse(const char* text) {
        Chord chord;
        while (const char* plus = strchr(text, '+')) {
            const size_t n = plus - text;
            unsigned bit = n == 5 && !strncasecmp(text, "Shift", 5)   ? Shift
                           : n == 4 && !strncasecmp(text, "Ctrl", 4)  ? Ctrl
                           : n == 3 && !strncasecmp(text, "Alt", 3)   ? Alt
                           : n == 5 && !strncasecmp(text, "Super", 5) ? Super
                                                                      : 0u;
            if (!bit || (bit & chord.modifiers))
                return {};
            chord.modifiers |= bit;
            text = plus + 1;
        }
        chord.symbol =
            !strcasecmp(text, "Enter")
                ? XKB_KEY_Return
                : xkb_keysym_to_lower(xkb_keysym_from_name(text, XKB_KEYSYM_CASE_INSENSITIVE));
        return chord;
    }
};

enum TerminalAction { PageUp, PageDown, Copy, Paste, NoAction };

inline constexpr struct {
    const char* key;
    const char* label;
    const char* chord;
} actions[] = {
    {"page_up", "Page up", "Shift+Page_Up"},
    {"page_down", "Page down", "Shift+Page_Down"},
    {"copy", "Copy", "Ctrl+Shift+c"},
    {"paste", "Paste", "Ctrl+Shift+v"},
};

static_assert(sizeof(actions) / sizeof(*actions) == NoAction);

struct Keys {
    Chord bindings[NoAction];

    void load() {
        for (unsigned i = 0; i < NoAction; ++i)
            bindings[i] = Chord::parse(actions[i].chord);
        char path[PATH_MAX];
        if (appearance_path(path, sizeof(path)))
            appearance_read(
                path, "terminal.key.",
                [](void* p, const char* name, const char* value) {
                    for (unsigned i = 0; i < NoAction; ++i) {
                        if (strcmp(name, actions[i].key))
                            continue;
                        auto chord = Chord::parse(value);
                        if (chord.symbol || !strcmp(value, "off"))
                            static_cast<Keys*>(p)->bindings[i] = chord;
                    }
                },
                this);
    }

    TerminalAction lookup(xkb_state* state, xkb_keycode_t key, unsigned mods) const {
        if (!state)
            return NoAction;
        const xkb_keysym_t* syms;
        auto layout = xkb_state_key_get_layout(state, key);
        if (xkb_keymap_key_get_syms_by_level(xkb_state_get_keymap(state), key, layout, 0, &syms) !=
            1)
            return NoAction;
        Chord chord{mods, xkb_keysym_to_lower(*syms)};
        if (!chord.symbol)
            return NoAction;
        for (unsigned i = 0; i < NoAction; ++i)
            if (bindings[i] == chord)
                return static_cast<TerminalAction>(i);
        return NoAction;
    }
};
}
