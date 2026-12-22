// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <pty.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <wayland-client.h>
#include <xkbcommon/xkbcommon.h>

#include <tunix/ipc.h>
#include <tunix/font8x8.h>
#include "shared/services/terminal/cursor.hpp"

#include "xdg-shell-client.h"
#include "decoration-client.h"
#include "viewport-client.h"
#include "scale-client.h"
#include "tunix-appearance-v1-client.h"
#include "tvvt_clipboard.hpp"
#include "tvvt_compose.hpp"
#include "tvvt_config.h"
#include "terminal_keys.hpp"
#include "tvvt_font.hpp"
#include "tvvt_history.hpp"

namespace {
using Screen = terminal_service::GraphicalScreen;
using Cell = terminal_service::GraphicalCell;

uint64_t monotonic() {
    timespec now{};
    clock_gettime(CLOCK_MONOTONIC, &now);
    return uint64_t(now.tv_sec) * 1000000000 + now.tv_nsec;
}

class Terminal {
public:
    wl_display* display{};
    wl_compositor* compositor{};
    wl_shm* shm{};
    wl_surface* surface{};
    wp_viewporter* viewporter{};
    wp_viewport* viewport{};
    wp_fractional_scale_manager_v1* scales{};
    xdg_wm_base* shell{};
    zxdg_decoration_manager_v1* decorations{};
    tunix_appearance_v1* appearance{};
    wl_seat* seat{};
    wl_keyboard* keyboard{};
    TerminalClipboard clipboard;
    bool paste_started{}, paste_bracket{};
    unsigned utf8_needed{}, utf8_length{};
    char utf8_pending[4]{};
    wl_pointer* pointer{};
    unsigned mouse_x{}, mouse_y{}, buttons{};
    bool selecting{}, shift{}, alt{}, ctrl{};
    unsigned selection_start = UINT_MAX, selection_end = UINT_MAX;
    char* selection{};
    size_t selection_size{};
    TerminalHistory<Cell> history;
    uint32_t repeating{};
    int repeat_rate{}, repeat_delay{};
    uint64_t repeat_at = UINT64_MAX;

    struct Frame {
        wl_buffer* buffer{};
        uint32_t* pixels{};
        Cell* displayed{};
        bool* stale{};
        size_t bytes{};
        unsigned cursor = UINT_MAX, shape = TU_CURSOR_NONE;
        bool busy{}, fresh = true;

        void discard() {
            if (buffer)
                wl_buffer_destroy(buffer);
            if (pixels)
                munmap(pixels, bytes);
            free(displayed);
            free(stale);
            *this = {};
        }
    } frames[2];

    unsigned recent{};
    xkb_context* context{};
    xkb_state* keys{};

    tvvt_config config;
    tvvt::Keys shortcuts;
    unsigned shortcut_mods{};
    TerminalFont font;
    Screen screen{};
    terminal_service::CursorBlink blink;
    // PTY dimensions and damage use buffer pixels. XDG configure and
    // pointer events use logical coordinates, even at a fractional scale.
    unsigned width{}, height{}, next_width{}, next_height{};
    unsigned logical_width{}, logical_height{}, next_logical_width{}, next_logical_height{};
    unsigned scale{120}, next_scale{120};
    unsigned old_cursor = UINT_MAX, old_shape = TU_CURSOR_NONE;
    bool configured{}, full_damage{}, closed{}, ended{}, failed{};
    int master = -1;
    pid_t child = -1;

    // Backpressure on the master is independent of display buffer release.
    char* input{};
    size_t input_size{}, input_capacity{};

    ~Terminal() {
        if (master >= 0)
            close(master);
        if (child > 0)
            waitpid(child, nullptr, WNOHANG);
        for (auto& frame : frames)
            frame.discard();
        free(input);
        free(selection);
        free(screen.cells);
        free(screen.dirty);
        if (keys)
            xkb_state_unref(keys);
        if (context)
            xkb_context_unref(context);
        if (appearance)
            tunix_appearance_v1_destroy(appearance);
        if (display)
            wl_display_disconnect(display);
    }

    bool start_window();
    bool allocate_frame(Frame& frame, unsigned cols, unsigned rows, size_t bytes);

    bool buffers_busy() const {
        return frames[recent].busy && (!desktop_background || frames[recent ^ 1].busy);
    }

    bool desktop_background{}, windowed{}, reload_pending{};
    void reload_appearance();
    bool start_child(char* const* command);
    bool resize();
    bool apply_geometry();

    void damage(unsigned x, unsigned y, unsigned w, unsigned h) {
        if (wl_surface_get_version(surface) >= WL_SURFACE_DAMAGE_BUFFER_SINCE_VERSION)
            wl_surface_damage_buffer(surface, x, y, w, h);
        else
            wl_surface_damage(surface, x, y, w, h);
    }

    bool render(uint64_t now);
    int run();

    void queue(const char* bytes, size_t count) {
        if (!count)
            return;
        if (count > SIZE_MAX - input_size) {
            failed = closed = true;
            return;
        }
        const size_t needed = input_size + count;
        if (needed > input_capacity) {
            const size_t grown = input_capacity <= SIZE_MAX / 2 ? input_capacity * 2 : SIZE_MAX;
            const size_t capacity = grown > needed ? grown : needed;
            auto* storage = static_cast<char*>(realloc(input, capacity));
            if (!storage) {
                failed = closed = true;
                return;
            }
            input = storage;
            input_capacity = capacity;
        }
        memcpy(input + input_size, bytes, count);
        input_size = needed;
    }

    Cell visible_cell(unsigned row, unsigned col) const;
    void select(uint32_t serial);
    void paste(bool primary);
    void drain_paste();
    void finish_paste();
    void mouse_report(unsigned button, bool release);
    void motion(int x, int y);
    void button(unsigned button, bool down, uint32_t serial);
    void wheel(int steps);
    void scroll_history(int rows);
};

void keymap(void* data, wl_keyboard*, uint32_t format, int fd, uint32_t bytes) {
    auto& terminal = *static_cast<Terminal*>(data);
    if (format != WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1 || !bytes) {
        close(fd);
        return;
    }
    void* mapping = mmap(nullptr, bytes, PROT_READ, MAP_SHARED, fd, 0);
    close(fd);
    if (mapping == MAP_FAILED)
        return;
    const auto* text = static_cast<const char*>(mapping);
    auto* map = !text[bytes - 1]
                    ? xkb_keymap_new_from_string(terminal.context, text, XKB_KEYMAP_FORMAT_TEXT_V1,
                                                 XKB_KEYMAP_COMPILE_NO_FLAGS)
                    : nullptr;
    munmap(mapping, bytes);
    if (!map)
        return;
    auto* state = xkb_state_new(map);
    xkb_keymap_unref(map);
    if (terminal.keys)
        xkb_state_unref(terminal.keys);
    terminal.keys = state;
}

void send_key(Terminal& terminal, uint32_t code, tvvt::TerminalAction action) {
    if (!terminal.keys)
        return;
    terminal.finish_paste();
    code += 8; // Wayland reports evdev codes, XKB starts eight positions later.
    const auto symbol = xkb_state_key_get_one_sym(terminal.keys, code);
    switch (action) {
    case tvvt::PageUp:
        terminal.scroll_history(terminal.screen.height);
        return;
    case tvvt::PageDown:
        terminal.scroll_history(-int(terminal.screen.height));
        return;
    case tvvt::Copy:
    case tvvt::Paste:
        return; // No new clipboard access on auto-repeat.
    default:
        break;
    }
    const char* sequence = nullptr;
    switch (symbol) {
    case XKB_KEY_Left:
        sequence = terminal.screen.application_cursor ? "\033OD" : "\033[D";
        break;
    case XKB_KEY_Right:
        sequence = terminal.screen.application_cursor ? "\033OC" : "\033[C";
        break;
    case XKB_KEY_Up:
        sequence = terminal.screen.application_cursor ? "\033OA" : "\033[A";
        break;
    case XKB_KEY_Down:
        sequence = terminal.screen.application_cursor ? "\033OB" : "\033[B";
        break;
    case XKB_KEY_Home:
        sequence = terminal.screen.application_cursor ? "\033OH" : "\033[H";
        break;
    case XKB_KEY_End:
        sequence = terminal.screen.application_cursor ? "\033OF" : "\033[F";
        break;
    case XKB_KEY_Insert:
        sequence = "\033[2~";
        break;
    case XKB_KEY_Delete:
        sequence = "\033[3~";
        break;
    case XKB_KEY_Page_Up:
        sequence = "\033[5~";
        break;
    case XKB_KEY_Page_Down:
        sequence = "\033[6~";
        break;
    case XKB_KEY_F1:
        sequence = "\033OP";
        break;
    case XKB_KEY_F2:
        sequence = "\033OQ";
        break;
    case XKB_KEY_F3:
        sequence = "\033OR";
        break;
    case XKB_KEY_F4:
        sequence = "\033OS";
        break;
    case XKB_KEY_F5:
        sequence = "\033[15~";
        break;
    case XKB_KEY_F6:
        sequence = "\033[17~";
        break;
    case XKB_KEY_F7:
        sequence = "\033[18~";
        break;
    case XKB_KEY_F8:
        sequence = "\033[19~";
        break;
    case XKB_KEY_F9:
        sequence = "\033[20~";
        break;
    case XKB_KEY_F10:
        sequence = "\033[21~";
        break;
    case XKB_KEY_F11:
        sequence = "\033[23~";
        break;
    case XKB_KEY_F12:
        sequence = "\033[24~";
        break;
    case XKB_KEY_BackSpace:
        sequence = "\177";
        break;
    default:
        break;
    }
    // Re-pressing Shift between page steps must not jump to the bottom.
    // Only input which actually reaches the PTY should leave scrollback.
    char bytes[8];
    const int count =
        sequence ? 0 : xkb_state_key_get_utf8(terminal.keys, code, bytes, sizeof(bytes));
    if (!sequence && (count <= 0 || size_t(count) >= sizeof(bytes)))
        return;
    if (terminal.history.view) {
        terminal.history.view = nullptr;
        terminal.full_damage = true;
    }
    if (terminal.alt)
        terminal.queue("\033", 1);
    if (sequence) {
        terminal.queue(sequence, strlen(sequence));
        return;
    }
    terminal.queue(bytes, count);
}

void key(void* data, wl_keyboard*, uint32_t serial, uint32_t, uint32_t code, uint32_t state) {
    auto& terminal = *static_cast<Terminal*>(data);
    if (state != WL_KEYBOARD_KEY_STATE_PRESSED) {
        if (terminal.repeating == code)
            terminal.repeat_at = UINT64_MAX;
        return;
    }
    // A real event serial grants ownership. Key repeats never re-publish
    // the selection or queue extra copies of a running paste.
    const auto action = terminal.shortcuts.lookup(terminal.keys, code + 8, terminal.shortcut_mods);
    if (action == tvvt::Copy || action == tvvt::Paste) {
        terminal.repeat_at = UINT64_MAX;
        if (action == tvvt::Copy)
            terminal.clipboard.publish(false, serial, terminal.selection, terminal.selection_size);
        else
            terminal.paste(false);
        return;
    }
    send_key(terminal, code, action);
    if (terminal.keys && terminal.repeat_rate > 0 && terminal.repeat_delay >= 0 &&
        xkb_keymap_key_repeats(xkb_state_get_keymap(terminal.keys), code + 8)) {
        terminal.repeating = code;
        terminal.repeat_at = monotonic() + uint64_t(terminal.repeat_delay) * 1000000;
    }
}

const wl_keyboard_listener keyboard_events{
    keymap,
    [](void*, wl_keyboard*, uint32_t, wl_surface*, wl_array*) {},
    [](void* data, wl_keyboard*, uint32_t, wl_surface*) {
        auto& terminal = *static_cast<Terminal*>(data);
        terminal.repeat_at = UINT64_MAX;
        terminal.finish_paste();
        terminal.clipboard.leave();
    },
    key,
    [](void* data, wl_keyboard*, uint32_t, uint32_t depressed, uint32_t latched, uint32_t locked,
       uint32_t group) {
        auto& terminal = *static_cast<Terminal*>(data);
        auto* state = terminal.keys;
        if (!state)
            return;
        xkb_state_update_mask(state, depressed, latched, locked, 0, 0, group);
        terminal.shift =
            xkb_state_mod_name_is_active(state, XKB_MOD_NAME_SHIFT, XKB_STATE_MODS_EFFECTIVE) > 0;
        terminal.alt =
            xkb_state_mod_name_is_active(state, XKB_MOD_NAME_ALT, XKB_STATE_MODS_EFFECTIVE) > 0;
        terminal.ctrl =
            xkb_state_mod_name_is_active(state, XKB_MOD_NAME_CTRL, XKB_STATE_MODS_EFFECTIVE) > 0;
        const bool super =
            xkb_state_mod_name_is_active(state, XKB_MOD_NAME_LOGO, XKB_STATE_MODS_EFFECTIVE) > 0;
        terminal.shortcut_mods = (terminal.ctrl ? tvvt::Ctrl : 0u) |
                                 (terminal.shift ? tvvt::Shift : 0u) |
                                 (terminal.alt ? tvvt::Alt : 0u) | (super ? tvvt::Super : 0u);
    },
    [](void* data, wl_keyboard*, int32_t rate, int32_t delay) {
        auto& terminal = *static_cast<Terminal*>(data);
        terminal.repeat_rate = rate;
        terminal.repeat_delay = delay;
        terminal.repeat_at = UINT64_MAX;
    },
};

const wl_pointer_listener pointer_events{
    [](void* data, wl_pointer*, uint32_t, wl_surface*, wl_fixed_t x, wl_fixed_t y) {
        static_cast<Terminal*>(data)->motion(wl_fixed_to_int(x), wl_fixed_to_int(y));
    },
    [](void* data, wl_pointer*, uint32_t, wl_surface*) {
        auto& terminal = *static_cast<Terminal*>(data);
        terminal.buttons = 0;
        terminal.selecting = false;
    },
    [](void* data, wl_pointer*, uint32_t, wl_fixed_t x, wl_fixed_t y) {
        static_cast<Terminal*>(data)->motion(wl_fixed_to_int(x), wl_fixed_to_int(y));
    },
    [](void* data, wl_pointer*, uint32_t serial, uint32_t, uint32_t code, uint32_t state) {
        if (code >= 272 && code <= 274)
            static_cast<Terminal*>(data)->button(code == 273   ? 2
                                                 : code == 274 ? 1
                                                               : 0,
                                                 state == WL_POINTER_BUTTON_STATE_PRESSED, serial);
    },
    [](void*, wl_pointer*, uint32_t, uint32_t, wl_fixed_t) {},
    [](void*, wl_pointer*) {},
    [](void*, wl_pointer*, uint32_t) {},
    [](void*, wl_pointer*, uint32_t, uint32_t) {},
    [](void* data, wl_pointer*, uint32_t axis, int32_t steps) {
        if (axis == WL_POINTER_AXIS_VERTICAL_SCROLL)
            static_cast<Terminal*>(data)->wheel(-steps);
    },
    nullptr,
    nullptr,
};

const wl_seat_listener seat_events{
    [](void* data, wl_seat* seat, uint32_t capabilities) {
        auto& terminal = *static_cast<Terminal*>(data);
        if ((capabilities & WL_SEAT_CAPABILITY_KEYBOARD) && !terminal.keyboard) {
            terminal.keyboard = wl_seat_get_keyboard(seat);
            wl_keyboard_add_listener(terminal.keyboard, &keyboard_events, data);
        } else if (!(capabilities & WL_SEAT_CAPABILITY_KEYBOARD) && terminal.keyboard) {
            wl_keyboard_release(terminal.keyboard);
            terminal.keyboard = nullptr;
            terminal.repeat_at = UINT64_MAX;
        }
        if ((capabilities & WL_SEAT_CAPABILITY_POINTER) && !terminal.pointer) {
            terminal.pointer = wl_seat_get_pointer(seat);
            wl_pointer_add_listener(terminal.pointer, &pointer_events, data);
        } else if (!(capabilities & WL_SEAT_CAPABILITY_POINTER) && terminal.pointer) {
            wl_pointer_release(terminal.pointer);
            terminal.pointer = nullptr;
        }
    },
    [](void*, wl_seat*, const char*) {},
};

const tunix_appearance_v1_listener appearance_events{
    [](void* data, tunix_appearance_v1*) { static_cast<Terminal*>(data)->reload_pending = true; },
    [](void*, tunix_appearance_v1*, const char*) {},
    [](void* data, tunix_appearance_v1*, uint32_t, uint32_t) {
        static_cast<Terminal*>(data)->reload_pending = true;
    },
};

const wl_registry_listener registry_events{
    [](void* data, wl_registry* registry, uint32_t id, const char* name, uint32_t version) {
        auto& terminal = *static_cast<Terminal*>(data);
        if (!strcmp(name, wl_compositor_interface.name))
            terminal.compositor = static_cast<wl_compositor*>(
                wl_registry_bind(registry, id, &wl_compositor_interface, version >= 4 ? 4 : 1));
        else if (!strcmp(name, wp_viewporter_interface.name))
            terminal.viewporter = static_cast<wp_viewporter*>(
                wl_registry_bind(registry, id, &wp_viewporter_interface, 1));
        else if (!strcmp(name, wp_fractional_scale_manager_v1_interface.name))
            terminal.scales = static_cast<wp_fractional_scale_manager_v1*>(
                wl_registry_bind(registry, id, &wp_fractional_scale_manager_v1_interface, 1));
        else if (!strcmp(name, wl_shm_interface.name))
            terminal.shm =
                static_cast<wl_shm*>(wl_registry_bind(registry, id, &wl_shm_interface, 1));
        else if (terminal.windowed && !strcmp(name, zxdg_decoration_manager_v1_interface.name))
            terminal.decorations = static_cast<zxdg_decoration_manager_v1*>(
                wl_registry_bind(registry, id, &zxdg_decoration_manager_v1_interface, 1));
        else if (!strcmp(name, xdg_wm_base_interface.name))
            terminal.shell = static_cast<xdg_wm_base*>(
                wl_registry_bind(registry, id, &xdg_wm_base_interface, 1));
        else if (!strcmp(name, tunix_appearance_v1_interface.name)) {
            terminal.appearance = static_cast<tunix_appearance_v1*>(wl_registry_bind(
                registry, id, &tunix_appearance_v1_interface, version >= 2 ? 2 : 1));
            if (terminal.appearance)
                tunix_appearance_v1_add_listener(terminal.appearance, &appearance_events, data);
        } else if (!strcmp(name, wl_seat_interface.name) && version >= 5) {
            terminal.seat =
                static_cast<wl_seat*>(wl_registry_bind(registry, id, &wl_seat_interface, 5));
            wl_seat_add_listener(terminal.seat, &seat_events, data);
        } else
            terminal.clipboard.advertise(registry, id, name);
    },
    [](void*, wl_registry*, uint32_t) {},
};

const xdg_wm_base_listener shell_events{
    [](void*, xdg_wm_base* shell, uint32_t serial) { xdg_wm_base_pong(shell, serial); },
};
const xdg_surface_listener surface_events{
    [](void* data, xdg_surface* surface, uint32_t serial) {
        xdg_surface_ack_configure(surface, serial);
        static_cast<Terminal*>(data)->configured = true;
    },
};
const xdg_toplevel_listener toplevel_events{
    [](void* data, xdg_toplevel*, int32_t width, int32_t height, wl_array*) {
        auto& terminal = *static_cast<Terminal*>(data);
        if (width > 0 && height > 0) {
            terminal.next_logical_width = width;
            terminal.next_logical_height = height;
        }
    },
    [](void* data, xdg_toplevel*) { static_cast<Terminal*>(data)->closed = true; },
    nullptr,
    nullptr,
};
const wl_buffer_listener buffer_events{
    [](void* data, wl_buffer*) { static_cast<Terminal::Frame*>(data)->busy = false; },
};

Cell Terminal::visible_cell(unsigned row, unsigned col) const {
    auto* history_row = screen.alternate ? nullptr : history.view;
    while (history_row && row) {
        history_row = history_row->newer;
        --row;
    }
    if (!history_row)
        return screen.cells[row * screen.width + col];
    if (col < history_row->columns)
        return history_row->cells[col];
    return Screen::make_cell(' ', 7);
}

unsigned utf8(char* bytes, uint32_t scalar) {
    if (scalar < 0x80) {
        bytes[0] = scalar;
        return 1;
    }
    const unsigned count = scalar < 0x800 ? 2 : scalar < 0x10000 ? 3 : 4;
    for (unsigned i = count - 1; i; --i) {
        bytes[i] = 0x80 | (scalar & 63);
        scalar >>= 6;
    }
    bytes[0] = (0xf00 >> count) | scalar;
    return count;
}

void Terminal::select(uint32_t serial) {
    unsigned first = selection_start < selection_end ? selection_start : selection_end;
    unsigned last = selection_start < selection_end ? selection_end : selection_start;
    if (first == last)
        return;
    const unsigned cols = screen.width;
    if (Screen::scalar(visible_cell(first / cols, first % cols)) == Screen::continuation &&
        first % cols)
        --first;
    // Allow four UTF-8 bytes, a three-byte variation selector and a row delimiter.
    const size_t capacity = size_t(last - first + 1) * 8;
    auto* copy = static_cast<char*>(malloc(capacity));
    if (!copy)
        return;
    size_t used = 0;
    for (unsigned row = first / cols; row <= last / cols; ++row) {
        const unsigned begin = row == first / cols ? first % cols : 0;
        unsigned end = row == last / cols ? last % cols + 1 : cols;
        auto* saved = screen.alternate ? nullptr : history.view;
        for (unsigned i = 0; saved && i < row; ++i)
            saved = saved->newer;
        const bool wrapped = saved ? saved->wrapped : Screen::wrapped(visible_cell(row, cols - 1));
        if (!(wrapped && end == cols))
            while (end > begin && Screen::scalar(visible_cell(row, end - 1)) == ' ')
                --end;
        for (unsigned col = begin; col < end; ++col) {
            const auto cell = visible_cell(row, col);
            const auto scalar = Screen::scalar(cell);
            if (scalar == Screen::continuation)
                continue;
            used += utf8(copy + used, scalar);
            const auto presentation = Screen::character(cell) & Screen::presentation_mask;
            if (presentation)
                used +=
                    utf8(copy + used, presentation == Screen::emoji_presentation ? 0xfe0f : 0xfe0e);
        }
        if (row != last / cols && !wrapped)
            copy[used++] = '\n';
    }
    free(selection);
    selection = copy;
    selection_size = used;
    clipboard.publish(true, serial, selection, used);
}

void Terminal::finish_paste() {
    clipboard.stop_reading();
    if (paste_started && paste_bracket)
        queue("\033[201~", 6);
    paste_started = paste_bracket = false;
    utf8_length = utf8_needed = 0;
}

// Bound scratch space by a read quantum, not by total selection length.
// Accept valid UTF-8 text, tabs and line breaks. In particular a remote
// source cannot forge ESC [ 201 ~ to end bracketed paste before we do.
void Terminal::drain_paste() {
    char bytes[4096];
    const ssize_t size = clipboard.receive(bytes, sizeof(bytes));
    if (size <= 0) {
        if (size == 0)
            finish_paste();
        return;
    }
    char clean[sizeof(bytes) + 3];
    size_t count = 0;
    for (ssize_t i = 0; i < size; ++i) {
        const unsigned char c = bytes[i];
        if (utf8_needed && (c & 0xc0) == 0x80) {
            utf8_pending[utf8_length++] = c;
            if (--utf8_needed)
                continue;
            const unsigned char lead = utf8_pending[0], next = utf8_pending[1];
            if (!(lead == 0xc2 && next < 0xa0) && !(lead == 0xe0 && next < 0xa0) &&
                !(lead == 0xed && next >= 0xa0) && !(lead == 0xf0 && next < 0x90) &&
                !(lead == 0xf4 && next >= 0x90)) {
                memcpy(clean + count, utf8_pending, utf8_length);
                count += utf8_length;
            }
            utf8_length = 0;
            continue;
        }
        utf8_needed = utf8_length = 0;
        if ((c >= ' ' && c < 0x7f) || c == '\n' || c == '\r' || c == '\t')
            clean[count++] = c;
        else if (c >= 0xc2 && c <= 0xf4) {
            utf8_pending[utf8_length++] = c;
            utf8_needed = c < 0xe0 ? 1 : c < 0xf0 ? 2 : 3;
        }
    }
    if (!count)
        return;
    if (!paste_started) {
        paste_started = true;
        paste_bracket = screen.bracketed_paste;
        if (paste_bracket)
            queue("\033[200~", 6);
    }
    queue(clean, count);
}

void Terminal::paste(bool primary) {
    finish_paste();
    if (history.view) {
        history.view = nullptr;
        full_damage = true;
    }
    if (clipboard.supported(primary)) {
        clipboard.request(primary);
        return;
    }
    // twc has no selection manager. Keep paste local to its one terminal.
    if (!selection_size)
        return;
    if (screen.bracketed_paste)
        queue("\033[200~", 6);
    // Text copied from terminal cells cannot contain an embedded CSI delimiter.
    queue(selection, selection_size);
    if (screen.bracketed_paste)
        queue("\033[201~", 6);
}

void Terminal::mouse_report(unsigned button, bool release) {
    // Never insert an application mouse sequence between bracketed-paste
    // delimiters. Ignore incidental motion and finish before click reports.
    if (paste_started) {
        if (button & 32)
            return;
        finish_paste();
    }
    unsigned flags = (shift ? 4 : 0) | (alt ? 8 : 0) | (ctrl ? 16 : 0);
    if (screen.sgr_mouse) {
        char message[64];
        const int count = snprintf(message, sizeof(message), "\033[<%u;%u;%u%c", flags | button,
                                   mouse_x + 1, mouse_y + 1, release ? 'm' : 'M');
        if (count > 0 && size_t(count) < sizeof(message))
            queue(message, count);
    } else if (mouse_x < 223 && mouse_y < 223) {
        const char message[]{27,
                             '[',
                             'M',
                             char(32 + (flags | (release ? 3u : button))),
                             char(mouse_x + 33),
                             char(mouse_y + 33)};
        queue(message, sizeof(message));
    }
}

void Terminal::motion(int x, int y) {
    if (!screen.width || !screen.height)
        return;
    const unsigned col = x < 0 ? 0 : uint64_t(x) * width / logical_width / font.width;
    const unsigned row = y < 0 ? 0 : uint64_t(y) * height / logical_height / font.height;
    const unsigned next_x = col < screen.width ? col : screen.width - 1;
    const unsigned next_y = row < screen.height ? row : screen.height - 1;
    if (next_x == mouse_x && next_y == mouse_y)
        return;
    mouse_x = next_x;
    mouse_y = next_y;
    if (selecting) {
        selection_end = mouse_y * screen.width + mouse_x;
        full_damage = true;
    } else if (!shift && !history.view &&
               (screen.mouse_mode == 1003 || (screen.mouse_mode == 1002 && buttons))) {
        const unsigned pressed = buttons ? unsigned(__builtin_ctz(buttons)) : 3;
        mouse_report(32 + pressed, false);
    }
}

void Terminal::button(unsigned button, bool down, uint32_t serial) {
    if (!screen.width || !screen.height)
        return;
    const unsigned bit = 1u << button;
    if (!down && (buttons & bit)) {
        buttons &= ~bit;
        if (screen.mouse_mode)
            mouse_report(button, true);
        return;
    }
    if (down && screen.mouse_mode && !shift && !history.view) {
        buttons |= bit;
        mouse_report(button, false);
        return;
    }
    if (button == 1 && down)
        paste(true);
    if (button == 0) {
        if (down) {
            selection_start = selection_end = mouse_y * screen.width + mouse_x;
            selecting = true;
        } else if (selecting) {
            select(serial);
            selecting = false;
        }
        full_damage = true;
    }
}

void Terminal::wheel(int steps) {
    if (screen.mouse_mode && !shift && !history.view) {
        const unsigned code = steps > 0 ? 64 : 65;
        while (steps) {
            mouse_report(code, false);
            steps += steps > 0 ? -1 : 1;
        }
    } else
        scroll_history(steps);
}

void Terminal::scroll_history(int rows) {
    if (screen.alternate)
        return;
    auto* previous = history.view;
    history.move(rows);
    if (history.view == previous)
        return;
    selection_start = selection_end = UINT_MAX;
    selecting = false;
    full_damage = true;
}

bool Terminal::start_window() {
    tvvt_load(&config);
    shortcuts.load();
    if (!font.open(config.font, config.fallback, config.emoji, config.pixels) &&
        !font.open(TerminalFont::primary, TerminalFont::fallback, config.emoji, 13)) {
        errno = EINVAL;
        return false;
    }
    history.budget = config.history_bytes;
    screen.default_cursor_shape = config.cursor;
    screen.default_cursor_blink = config.blink;
    screen.wide_cells = true;
    screen.compose = compose_latin;
    screen.history_context = &history;
    screen.save_history = [](void* context, const Cell* row, unsigned cols, bool wrapped) {
        static_cast<TerminalHistory<Cell>*>(context)->push(row, cols, wrapped);
    };
    context = xkb_context_new(XKB_CONTEXT_NO_ENVIRONMENT_NAMES);
    display = wl_display_connect(nullptr);
    if (!context || !display)
        return false;
    auto* registry = wl_display_get_registry(display);
    if (!registry)
        return false;
    wl_registry_add_listener(registry, &registry_events, this);
    if (wl_display_roundtrip(display) < 0 || !compositor || !shm || !shell || !seat)
        return false;
    if (!clipboard.connect(seat))
        return false;
    xdg_wm_base_add_listener(shell, &shell_events, this);
    surface = wl_compositor_create_surface(compositor);
    if (!surface)
        return false;
    if (scales && viewporter && wl_surface_get_version(surface) >= 4) {
        static const wp_fractional_scale_v1_listener events{
            [](void* data, wp_fractional_scale_v1*, uint32_t preferred) {
                if (preferred)
                    static_cast<Terminal*>(data)->next_scale = preferred;
            },
        };
        viewport = wp_viewporter_get_viewport(viewporter, surface);
        auto* preferred = wp_fractional_scale_manager_v1_get_fractional_scale(scales, surface);
        if (!viewport || !preferred ||
            wp_fractional_scale_v1_add_listener(preferred, &events, this))
            return false;
    }
    auto* role = xdg_wm_base_get_xdg_surface(shell, surface);
    if (!role)
        return false;
    xdg_surface_add_listener(role, &surface_events, this);
    auto* toplevel = xdg_surface_get_toplevel(role);
    if (!toplevel)
        return false;
    xdg_toplevel_add_listener(toplevel, &toplevel_events, this);
    xdg_toplevel_set_title(toplevel, "TVVT Terminal");
    xdg_toplevel_set_app_id(toplevel, "tvvtt");
    if (decorations) {
        auto* frame = zxdg_decoration_manager_v1_get_toplevel_decoration(decorations, toplevel);
        if (frame)
            zxdg_toplevel_decoration_v1_set_mode(frame,
                                                 ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
    }
    if (!desktop_background && !windowed)
        xdg_toplevel_set_fullscreen(toplevel, nullptr);
    wl_surface_commit(surface);
    while (!configured && !closed)
        if (wl_display_dispatch(display) < 0)
            return false;
    return !closed && apply_geometry();
}

bool Terminal::allocate_frame(Frame& frame, unsigned cols, unsigned rows, size_t bytes) {
    frame.bytes = bytes;
    frame.displayed = static_cast<Cell*>(malloc(size_t(cols) * rows * sizeof(Cell)));
    frame.stale = static_cast<bool*>(calloc(rows, sizeof(bool)));
    if (!frame.displayed || !frame.stale)
        return false;
    const int fd = tunix_shm_create((bytes + 4095) & ~uint64_t(4095), O_CLOEXEC);
    if (fd < 0)
        return false;
    void* mapping = mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (mapping != MAP_FAILED)
        frame.pixels = static_cast<uint32_t*>(mapping);
    auto* pool = frame.pixels ? wl_shm_create_pool(shm, fd, bytes) : nullptr;
    close(fd);
    if (!pool)
        return false;
    frame.buffer = wl_shm_pool_create_buffer(pool, 0, next_width, next_height, next_width * 4,
                                             WL_SHM_FORMAT_XRGB8888);
    wl_shm_pool_destroy(pool);
    if (!frame.buffer)
        return false;
    for (size_t i = 0; i < bytes / sizeof(uint32_t); ++i)
        frame.pixels[i] = config.colors[0];
    return true;
}

bool Terminal::apply_geometry() {
    if (scale == next_scale && logical_width == next_logical_width &&
        logical_height == next_logical_height && width)
        return true;
    const auto w = (uint64_t(next_logical_width) * next_scale + 60) / 120;
    const auto h = (uint64_t(next_logical_height) * next_scale + 60) / 120;
    if (!w || !h || w > USHRT_MAX || h > USHRT_MAX)
        return false;
    next_width = w;
    next_height = h;
    TerminalFont replacement;
    if (scale != next_scale) {
        const unsigned pixels = (uint64_t(config.pixels) * next_scale + 60) / 120;
        if (!replacement.open(config.font, config.fallback, config.emoji, pixels) &&
            !replacement.open(TerminalFont::primary, TerminalFont::fallback, config.emoji, pixels))
            return false;
        font.swap(replacement);
    }
    if (!resize()) {
        if (scale != next_scale)
            font.swap(replacement);
        return false;
    }
    logical_width = next_logical_width;
    logical_height = next_logical_height;
    scale = next_scale;
    if (viewport)
        wp_viewport_set_destination(viewport, logical_width, logical_height);
    return true;
}

bool Terminal::resize() {
    const unsigned cols = next_width / font.width, rows = next_height / font.height;
    const uint64_t bytes = uint64_t(next_width) * next_height * 4;
    if (!cols || !rows || next_width > USHRT_MAX || next_height > USHRT_MAX || bytes > INT_MAX) {
        errno = EOVERFLOW;
        return false;
    }
    auto* grid = static_cast<Cell*>(calloc(size_t(cols) * rows * 2, sizeof(Cell)));
    auto* dirty = static_cast<bool*>(malloc(rows * sizeof(bool)));
    Frame prepared[2];
    const unsigned count = desktop_background ? 2 : 1;
    bool ready = grid && dirty;
    for (unsigned i = 0; ready && i < count; ++i)
        ready = allocate_frame(prepared[i], cols, rows, bytes);
    if (!ready) {
        for (auto& frame : prepared)
            frame.discard();
        free(grid);
        free(dirty);
        return false;
    }
    const winsize size{static_cast<unsigned short>(rows), static_cast<unsigned short>(cols),
                       static_cast<unsigned short>(next_width),
                       static_cast<unsigned short>(next_height)};
    if (master >= 0 && ioctl(master, TIOCSWINSZ, &size)) {
        for (auto& frame : prepared)
            frame.discard();
        free(grid);
        free(dirty);
        return false;
    }
    for (unsigned i = 0; i < count; ++i) {
        frames[i].discard();
        frames[i] = prepared[i];
        wl_buffer_add_listener(frames[i].buffer, &buffer_events, &frames[i]);
    }
    recent = 0;

    auto* old_grid = screen.cells;
    auto* old_dirty = screen.dirty;
    if (old_grid)
        screen.resize(cols, rows, grid, dirty);
    else
        screen.initialize(cols, rows, grid, dirty);
    free(old_grid);
    free(old_dirty);
    width = next_width;
    height = next_height;
    selection_start = selection_end = UINT_MAX;
    selecting = false;
    mouse_x = mouse_x < cols ? mouse_x : cols - 1;
    mouse_y = mouse_y < rows ? mouse_y : rows - 1;
    full_damage = true;
    old_cursor = UINT_MAX;
    return true;
}

void Terminal::reload_appearance() {
    reload_pending = false;
    tvvt_config next{};
    tvvt_load(&next);
    shortcuts.load();

    const bool font_changed = config.pixels != next.pixels || strcmp(config.font, next.font) ||
                              strcmp(config.fallback, next.fallback) ||
                              strcmp(config.emoji, next.emoji);
    if (!font_changed && !memcmp(config.colors, next.colors, sizeof(next.colors)) &&
        config.cursor == next.cursor && config.blink == next.blink && config.bold == next.bold &&
        config.bold_bright == next.bold_bright && config.antialias == next.antialias &&
        config.history_bytes == next.history_bytes)
        return;
    if (font_changed) {
        TerminalFont candidate;
        if (!candidate.open(next.font, next.fallback, next.emoji,
                            (uint64_t(next.pixels) * scale + 60) / 120)) {
            fputs("tvvtt: could not load the selected font\n", stderr);
            return;
        }
        const auto previous = config;
        config = next;
        font.swap(candidate);
        if (!resize()) {
            font.swap(candidate);
            config = previous;
            perror("tvvtt: could not resize for new font");
            return;
        }
    }
    if (screen.cursor_shape == screen.default_cursor_shape)
        screen.cursor_shape = next.cursor;
    if (screen.cursor_blink == screen.default_cursor_blink)
        screen.cursor_blink = next.blink;
    screen.default_cursor_shape = next.cursor;
    screen.default_cursor_blink = next.blink;
    if (history.used > next.history_bytes) {
        selection_start = selection_end = UINT_MAX;
        selecting = false;
    }
    history.limit(next.history_bytes);
    config = next;
    full_damage = true;
}

bool Terminal::start_child(char* const* command) {
    const char* shell = getenv("SHELL");
    char* login = nullptr;
    if (!command) {
        if (!shell || shell[0] != '/')
            shell = "/bin/sh";
        const char* name = strrchr(shell, '/') + 1;
        const size_t length = strlen(name);
        login = static_cast<char*>(malloc(length + 2));
        if (!login)
            return false;
        login[0] = '-';
        memcpy(login + 1, name, length + 1);
    }
    const winsize size{static_cast<unsigned short>(screen.height),
                       static_cast<unsigned short>(screen.width),
                       static_cast<unsigned short>(width), static_cast<unsigned short>(height)};
    child = forkpty(&master, nullptr, nullptr, &size);
    if (!child) {
        // The child opens its own Wayland connection through the desktop socket.
        close(wl_display_get_fd(display));
        unsetenv("WAYLAND_SOCKET");
        if (!desktop_background && !windowed) {
            unsetenv("WAYLAND_DISPLAY");
            unsetenv("XDG_RUNTIME_DIR");
        }
        if (!setenv("TERM", "xterm-256color", 1) && !setenv("COLORTERM", "truecolor", 1) &&
            !setenv("TERM_PROGRAM", "tvvt", 1)) {
            // Desktop entry expansion already produced argv. Never send
            // a selected filename through shell command parsing.
            if (command)
                execvp(command[0], command);
            else {
                char* argv[]{login, nullptr};
                execv(shell, argv);
            }
        }
        perror(command ? command[0] : "tvvtt: login shell");
        _exit(127);
    }
    free(login);
    return child > 0 && !fcntl(master, F_SETFL, O_NONBLOCK);
}

bool Terminal::render(uint64_t now) {
    if (buffers_busy())
        return true;
    if (reload_pending)
        reload_appearance();
    if (!apply_geometry())
        return false;
    unsigned active_cursor = blink.position(screen, now);
    if (screen.continued(active_cursor))
        --active_cursor;
    const unsigned cursor = history.view && !screen.alternate ? UINT_MAX : active_cursor;
    const unsigned shape = screen.cursor_shape;
    if (cursor != old_cursor || shape != old_shape) {
        if (old_cursor < screen.width * screen.height)
            screen.dirty[old_cursor / screen.width] = true;
        if (cursor < screen.width * screen.height)
            screen.dirty[cursor / screen.width] = true;
    }
    bool needs_draw = full_damage;
    for (unsigned row = 0; !needs_draw && row < screen.height; ++row)
        needs_draw = screen.dirty[row];
    if (!needs_draw)
        return true;
    const unsigned slot = frames[recent].busy ? recent ^ 1 : recent;
    auto& frame = frames[slot];
    auto& spare = frames[slot ^ 1];
    const bool repaint = full_damage || frame.fresh;
    if (desktop_background && full_damage)
        spare.fresh = true;
    auto* const displayed = frame.displayed;
    bool changed = repaint;
    const unsigned selected_first =
        selection_start < selection_end ? selection_start : selection_end;
    const unsigned selected_last =
        selection_start < selection_end ? selection_end : selection_start;
    const auto rgb = [&](uint32_t color) {
        return color & Screen::direct_color ? color & 0xffffff : config.colors[color];
    };
    auto* saved = screen.alternate ? nullptr : history.view;
    unsigned live_row = 0;
    for (unsigned row = 0; row < screen.height; ++row) {
        const auto* history_row = saved;
        const unsigned source_row = live_row;
        if (saved)
            saved = saved->newer;
        else
            ++live_row;
        if (!repaint && !screen.dirty[row] && !frame.stale[row])
            continue;
        if (desktop_background && screen.dirty[row])
            spare.stale[row] = true;
        frame.stale[row] = false;
        auto cell_at = [&](unsigned col) {
            if (!history_row)
                return screen.cells[source_row * screen.width + col];
            if (col < history_row->columns)
                return history_row->cells[col];
            return Screen::make_cell(' ', 7);
        };
        auto inverted = [&](unsigned index, unsigned col) {
            const bool continuation = col && Screen::scalar(cell_at(col)) == Screen::continuation;
            const unsigned lead = continuation ? index - 1 : index;
            const bool wide =
                col + 1 < screen.width && Screen::scalar(cell_at(col + 1)) == Screen::continuation;
            return (lead == cursor && shape == TU_CURSOR_BLOCK) ||
                   (selected_first != selected_last && lead <= selected_last &&
                    index + unsigned(wide) >= selected_first);
        };

        struct Span {
            unsigned begin, end;
        };

        const auto changes_from = [&](const Frame& reference) {
            const bool cursor_changed = cursor != reference.cursor || shape != reference.shape;
            const auto* cells = reference.displayed + size_t(row) * screen.width;
            const auto changed_cell = [&](unsigned col) {
                const unsigned index = row * screen.width + col;
                return cells[col] != cell_at(col) ||
                       (cursor_changed && (index == cursor || index == reference.cursor));
            };
            Span span{0, screen.width};
            while (span.begin < span.end && !changed_cell(span.begin))
                ++span.begin;
            while (span.end > span.begin && !changed_cell(span.end - 1))
                --span.end;
            if (span.begin == span.end)
                return span;
            // A continuation shares the pixel span of the preceding glyph.
            const auto pair_crosses = [&](unsigned column) {
                return column && column < screen.width &&
                       (Screen::scalar(cell_at(column)) == Screen::continuation ||
                        Screen::scalar(cells[column]) == Screen::continuation);
            };
            if (pair_crosses(span.begin))
                --span.begin;
            if (pair_crosses(span.end))
                ++span.end;
            return span;
        };
        const auto [begin, end] = repaint ? Span{0, screen.width} : changes_from(frame);
        if (!repaint && screen.dirty[row]) {
            // A recycled buffer can already contain the new pixels while the
            // compositor still shows something else. Damage is relative to
            // the last committed surface, independently of buffer repair.
            const auto damage = slot == recent ? Span{begin, end} : changes_from(frames[recent]);
            if (damage.begin != damage.end) {
                this->damage(damage.begin * font.width, row * font.height,
                             (damage.end - damage.begin) * font.width, font.height);
                changed = true;
            }
        }
        screen.dirty[row] = false;
        if (begin == end)
            continue;
        auto* row_pixels = frame.pixels + size_t(row) * font.height * width;
        const unsigned first = row * screen.width;
        for (unsigned col = begin; col < end; ++col) {
            const unsigned index = first + col;
            const auto cell = cell_at(col);
            displayed[index] = cell;
            const auto colors = Screen::display_colors(cell, config.bold_bright);
            const bool block = inverted(index, col);
            const uint32_t bg = rgb(block ? colors.foreground : colors.background);
            auto* dst = row_pixels + col * font.width;
            for (unsigned y = 0; y < font.height; ++y, dst += width)
                for (unsigned x = 0; x < font.width; ++x)
                    dst[x] = bg;
        }
        for (unsigned col = begin; col < end; ++col) {
            const unsigned index = first + col;
            const auto cell = cell_at(col);
            const auto scalar = Screen::scalar(cell);
            if (scalar == Screen::continuation)
                continue;
            const auto colors = Screen::display_colors(cell, config.bold_bright);
            const bool block = inverted(index, col);
            const uint32_t fg = rgb(block ? colors.background : colors.foreground);
            const uint32_t bg = rgb(block ? colors.foreground : colors.background);
            auto* dst = row_pixels + col * font.width;
            const unsigned columns =
                col + 1 < screen.width && Screen::scalar(cell_at(col + 1)) == Screen::continuation
                    ? 2
                    : 1;
            const auto flags = Screen::character(cell) & Screen::presentation_mask;
            const auto presentation =
                flags == Screen::emoji_presentation  ? TerminalFont::Presentation::emoji
                : flags == Screen::text_presentation ? TerminalFont::Presentation::text
                                                     : TerminalFont::Presentation::automatic;
            const bool bold = config.bold && (Screen::character(cell) & Screen::bold_glyph);
            if (!font.paint(scalar, dst, width, columns, fg, bg, presentation, bold,
                            config.antialias))
                font.paint('?', dst, width, columns, fg, bg, TerminalFont::Presentation::text, bold,
                           config.antialias);
        }
        if (cursor >= first && cursor - first < screen.width &&
            (shape == TU_CURSOR_UNDERLINE || shape == TU_CURSOR_BAR)) {
            auto* dst = row_pixels + (cursor - first) * font.width;
            const unsigned top = shape == TU_CURSOR_UNDERLINE ? font.height - 2 : 0;
            const unsigned span = shape == TU_CURSOR_UNDERLINE ? font.width : 2;
            for (unsigned y = top; y < font.height; ++y)
                for (unsigned x = 0; x < span; ++x)
                    dst[y * width + x] = 0xffffff;
        }
    }
    if (repaint) {
        for (unsigned y = 0; y < height; ++y) {
            const unsigned start = y < screen.height * font.height ? screen.width * font.width : 0;
            for (unsigned x = start; x < width; ++x)
                frame.pixels[size_t(y) * width + x] = config.colors[0];
        }
        damage(0, 0, width, height);
    }
    full_damage = frame.fresh = false;
    old_cursor = frame.cursor = cursor;
    old_shape = frame.shape = shape;
    if (changed) {
        wl_surface_attach(surface, frame.buffer, 0, 0);
        wl_surface_commit(surface);
        frame.busy = true;
        recent = slot;
    }
    return true;
}

int Terminal::run() {
    // A recipient can close its transfer pipe at any time. Install this
    // after forkpty so the shell retains its own SIGPIPE behavior.
    if (signal(SIGPIPE, SIG_IGN) == SIG_ERR)
        return 1;
    bool writable = true;
    while (!closed) {
        if (wl_display_dispatch_pending(display) < 0)
            return 1;
        const auto now = monotonic();
        if (now >= repeat_at && repeat_rate > 0) {
            send_key(*this, repeating, shortcuts.lookup(keys, repeating + 8, shortcut_mods));
            repeat_at = now + 1000000000u / unsigned(repeat_rate) + 1;
        }
        // Batch the keys from this dispatch into one nonblocking write.
        // Ordinary typing can use the shared PTY directly. Only ask poll
        // for a writable notification after a short or blocked write.
        if (writable && !ended && input_size) {
            const auto written = write(master, input, input_size);
            if (written > 0) {
                input_size -= written;
                if (input_size)
                    memmove(input, input + written, input_size);
            } else if (written < 0 && errno != EAGAIN && errno != EINTR && errno != EIO)
                return 1;
            writable = !input_size;
        }
        if (!render(now))
            return 1;
        if (wl_display_prepare_read(display) < 0)
            continue;
        const bool flush_blocked = wl_display_flush(display) < 0;
        if (flush_blocked && errno != EAGAIN) {
            wl_display_cancel_read(display);
            return 1;
        }
        if (ended && !flush_blocked && (desktop_background || !buffers_busy())) {
            wl_display_cancel_read(display);
            break;
        }
        pollfd* fds = clipboard.prepare(!ended && !input_size);
        fds[0] = {wl_display_get_fd(display), short(POLLIN | (flush_blocked ? POLLOUT : 0)), 0};
        fds[1] = {ended ? -1 : master, short(POLLIN | (input_size ? POLLOUT : 0)), 0};
        const uint64_t deadline =
            !buffers_busy() && blink.next_phase < repeat_at ? blink.next_phase : repeat_at;
        const int timeout = deadline == UINT64_MAX ? -1
                            : deadline <= now      ? 0
                                                   : (deadline - now + 999999) / 1000000;
        const int ready = poll(fds, clipboard.descriptors(), timeout);
        const int error = errno;
        if (ready > 0 && (fds[0].revents & POLLIN)) {
            if (wl_display_read_events(display) < 0)
                return 1;
        } else
            wl_display_cancel_read(display);
        if (ready < 0 && error != EINTR)
            return 1;
        if (ready <= 0)
            continue;
        clipboard.flush();
        if (!ended)
            drain_paste();
        if (fds[0].revents & (POLLHUP | POLLERR | POLLNVAL))
            return 1;
        if (fds[1].revents & POLLNVAL)
            return 1;
        if (fds[1].revents & (POLLIN | POLLHUP | POLLERR)) {
            uint8_t bytes[8192];
            const ssize_t count = read(master, bytes, sizeof(bytes));
            if (count > 0) {
                const bool previous_view = history.view != nullptr;
                screen.feed(bytes, count);
                if (previous_view || history.view || selection_start != UINT_MAX) {
                    full_damage = true;
                    selection_start = selection_end = UINT_MAX;
                    selecting = false;
                }
            } else if (!count || errno == EIO)
                ended = true;
            else if (errno != EAGAIN && errno != EINTR)
                return 1;
        }
        if (fds[1].revents & POLLOUT)
            writable = true;
    }
    if (!ended)
        return failed ? 1 : 0;
    int status;
    pid_t waited;
    do {
        waited = waitpid(child, &status, 0);
    } while (waited < 0 && errno == EINTR);
    if (waited == child)
        child = -1;
    return waited > 0 && WIFEXITED(status) ? WEXITSTATUS(status) : 1;
}
}

int main(int argc, char** argv) {
    Terminal terminal;
    char** command = argc >= 3 && !strcmp(argv[1], "-e") ? argv + 2 : nullptr;
    terminal.desktop_background = argc == 2 && !strcmp(argv[1], "--desktop-background");
    terminal.windowed = command || (argc == 2 && !strcmp(argv[1], "--window"));
    if (argc != 1 && !terminal.desktop_background && !terminal.windowed) {
        fputs("usage: tvvtt [--desktop-background | --window | -e PROGRAM [ARG...]]\n", stderr);
        return 2;
    }
    if (!terminal.start_window() || !terminal.start_child(command)) {
        perror("tvvtt");
        return 1;
    }
    return terminal.run();
}
