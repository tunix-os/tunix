// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#define NUMBER(n) "Super+" #n " = workspace " #n "\nSuper+Shift+" #n " = move-workspace " #n "\n"
#define ARROW(k, d) "Super+" k " = snap " d "\nSuper+Shift+" k " = move-monitor " d "\n"
static const char defaults[] =
    "Super+Escape = toggle-terminal\nSuper+Return = terminal\nSuper+space = launcher\n"
    "XF86AudioMute = audio-mute\nXF86AudioLowerVolume = audio-lower\n"
    "XF86AudioRaiseVolume = audio-raise\n"
    "Super+e = files\nSuper+Shift+e = edit-panels\n"
    "Alt+Tab = cycle\nAlt+Shift+Tab = cycle-reverse\nAlt+F4 = close\n"
    "Super+Page_Up = workspace previous\nSuper+Page_Down = workspace next\n"
    "Super+Shift+Page_Up = move-workspace previous\nSuper+Shift+Page_Down = move-workspace next\n" NUMBER(
        1) NUMBER(2) NUMBER(3) NUMBER(4) NUMBER(5) NUMBER(6) NUMBER(7) NUMBER(8) NUMBER(9)
        ARROW("Left", "left") ARROW("Right", "right") ARROW("Up", "up") ARROW(
            "Down",
            "down") "Super+Ctrl+Home = snap up-left\nSuper+Ctrl+Page_Up = snap up-right\n"
                    "Super+Ctrl+End = snap down-left\nSuper+Ctrl+Page_Down = snap down-right\n"
                    "Super+f = fullscreen\nSuper+m = maximize\nSuper+h = minimize\n"
                    "Super+b = layout toggle\nSuper+v = split toggle\nSuper+Shift+f = floating\n"
                    "Super+minus = ratio -5\nSuper+equal = ratio +5\nSuper+x = swap\n"
                    "Super+w = overview\nSuper+l = lock\nPrint = screenshot\n"
                    "Super+Shift+s = region\nSuper+Shift+p = sharing\n"
                    "Super+Shift+r = reload\nSuper+Shift+q = logout\n";
#undef ARROW
#undef NUMBER
