// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stdint.h>
#include <tunix/terminal_cursor.h>
#include <stddef.h>
#include <tunix/terminal_cell.h>
#include "../../libc/unicode_properties.hpp"

namespace terminal_service {
/** Colors are either palette indices or tagged 24-bit RGB. Keeping both in
 * the cell preserves them through scrollback without a color table lifetime. */
struct GraphicalCell {
    uint32_t character;
    uint32_t foreground, background;

    bool operator==(const GraphicalCell&) const = default;
};

/** Owner-confined VT parser and grid. Parser state survives write boundaries.
 * Physical VTs retain the packed four-bit VGA ABI. The graphical VT can
 * independently use a palette index or direct RGB for each color. */
template <typename Cell, unsigned ColorBits> struct ScreenCells {
    static constexpr unsigned color_mask = (1u << ColorBits) - 1;
    static constexpr bool graphical = ColorBits == 25;
    static constexpr uint32_t direct_color = 0x1000000;
    static constexpr uint32_t soft_wrap = 0x400000;
    static constexpr uint32_t emoji_presentation = 0x800000, text_presentation = 0x200000;
    static constexpr uint32_t presentation_mask = emoji_presentation | text_presentation;
    static constexpr uint32_t continuation = 0x110000;
    static constexpr uint32_t bold_glyph = 0x1000000; // Graphical decoration; outside the scalar.
    static constexpr uint32_t bold_background =
        0x2000000; // SGR reverse video moved the logical foreground.

    static constexpr Cell make_cell(uint32_t character, uint64_t attribute) {
        if constexpr (graphical)
            return {character, uint32_t(attribute & color_mask), uint32_t(attribute >> ColorBits)};
        else
            return Cell(character) | (Cell(attribute) << 24);
    }

    static constexpr uint64_t colors(Cell cell) {
        if constexpr (graphical)
            return uint64_t(cell.background) << ColorBits | cell.foreground;
        else
            return cell >> 24;
    }

    static constexpr uint32_t character(Cell cell) {
        if constexpr (graphical)
            return cell.character;
        else
            return cell & 0xffffff;
    }

    static constexpr uint32_t scalar(Cell cell) {
        return character(cell) & 0x1fffff;
    }

    static constexpr bool wrapped(Cell cell) {
        return character(cell) & soft_wrap;
    }

    static constexpr void mark_wrapped(Cell& cell) {
        if constexpr (graphical)
            cell.character |= soft_wrap;
        else
            cell |= soft_wrap;
    }

    unsigned default_cursor_shape = TU_CURSOR_UNDERLINE;
    bool default_cursor_blink = true;
    bool wide_cells = false;
    uint32_t (*compose)(uint32_t, uint32_t) = nullptr;
    void (*save_history)(void*, const Cell*, unsigned, bool) = nullptr;
    void* history_context{};
    unsigned mouse_mode{};
    bool sgr_mouse{}, bracketed_paste{}, application_cursor{};
    unsigned width{}, height{};
    Cell *cells{}, *saved{};
    unsigned row = 0, column = 0, saved_row = 0, saved_column = 0;
    unsigned cursor_row = 0, cursor_column = 0, top = 0, bottom = height - 1;
    unsigned saved_top = 0, saved_bottom = height - 1;
    uint64_t cursor_attribute = 7, saved_attribute = 7, attribute = 7;
    bool cursor_reverse = false;
    bool saved_reverse = false, saved_wrap = false;
    unsigned params[graphical ? 16 : 8]{}, parameter = 0, length = 0;
    unsigned colon_fields{}, supplied_fields{}; ///< Bit per parsed field.
    bool bold{}, cursor_bold{}, saved_bold{};
    uint8_t state = 0, intermediate = 0;
    uint32_t last_printed = ' ';
    unsigned cursor_shape = TU_CURSOR_UNDERLINE, saved_shape = TU_CURSOR_UNDERLINE;
    bool cursor_blink = true, saved_blink = true, saved_visible = true, invalid_csi = false;
    uint64_t activity = 0; ///< Output activity restarts the visible blink phase.
    bool private_mode = false, visible = true, alternate = false, wrap = false;
    bool reverse = false;
    bool* dirty{};
    uint32_t utf8_scalar{};
    uint8_t utf8_remaining{};
    uint8_t utf8_min = 0x80, utf8_max = 0xbf;

    constexpr uint64_t cell_attribute() const {
        // Store logical colors separately so repeated SGR 7 is idempotent and
        // later color changes continue to apply while reverse video is active.
        const uint64_t fg = attribute & color_mask;
        const uint64_t bg = attribute >> ColorBits;
        return reverse ? (fg << ColorBits) | bg : (bg << ColorBits) | fg;
    }

    constexpr Cell styled_cell(uint32_t scalar) const {
        if constexpr (graphical) {
            if (bold) {
                scalar |= bold_glyph;
                if (reverse)
                    scalar |= bold_background;
            }
        }
        return make_cell(scalar, cell_attribute());
    }

    /** Apply the current preference at draw time, including to saved cells.
     * Reverse video moves the logical foreground and its intensity together. */
    static constexpr Cell display_colors(Cell cell, bool bold_is_bright)
        requires graphical
    {
        if (bold_is_bright && (cell.character & bold_glyph)) {
            auto& color = cell.character & bold_background ? cell.background : cell.foreground;
            if (color < 8)
                color += 8;
        }
        return cell;
    }

    // Storage belongs to the VT and survives terminal reset and alternate-screen switches.
    void initialize(unsigned w, unsigned h, Cell* grid, bool* damage) {
        const auto previous_shape = default_cursor_shape;
        const auto previous_blink = default_cursor_blink;
        const auto previous_wide = wide_cells;
        const auto previous_compose = compose;
        const auto previous_history = save_history;
        const auto previous_context = history_context;
        *this = ScreenCells{};
        cursor_shape = default_cursor_shape = previous_shape;
        cursor_blink = default_cursor_blink = previous_blink;
        wide_cells = previous_wide;
        compose = previous_compose;
        save_history = previous_history;
        history_context = previous_context;
        width = w;
        height = h;
        cells = grid;
        saved = grid + w * h;
        dirty = damage;
        bottom = saved_bottom = h - 1;
        clear(0, width * height);
    }

    /** Move both grids into caller-owned storage, retaining the visible
     * intersection, saved cursor and parser state across a viewport change. */
    void resize(unsigned w, unsigned h, Cell* grid, bool* damage) {
        const auto area = size_t(w) * h;
        for (unsigned y = 0; y < h; ++y) {
            damage[y] = true;
            for (unsigned x = 0; x < w; ++x) {
                const auto to = size_t(y) * w + x;
                const auto from = size_t(y) * width + x;
                const auto blank = styled_cell(' ');
                grid[to] = y < height && x < width ? cells[from] : blank;
                grid[area + to] = alternate && y < height && x < width ? saved[from] : blank;
            }
        }
        if (wide_cells && w < width) {
            for (unsigned y = 0; y < h && y < height; ++y) {
                if (scalar(cells[y * width + w]) == continuation)
                    grid[y * w + w - 1] = styled_cell(' ');
                if (alternate && scalar(saved[y * width + w]) == continuation)
                    grid[area + y * w + w - 1] = styled_cell(' ');
            }
        }
        auto clamp = [](unsigned& n, unsigned limit) {
            if (n >= limit)
                n = limit - 1;
        };
        clamp(row, h);
        clamp(saved_row, h);
        clamp(cursor_row, h);
        clamp(column, w);
        clamp(saved_column, w);
        clamp(cursor_column, w);
        if (bottom == height - 1)
            bottom = h - 1;
        if (saved_bottom == height - 1)
            saved_bottom = h - 1;
        clamp(bottom, h);
        clamp(saved_bottom, h);
        if (top >= bottom)
            top = 0;
        if (saved_top >= saved_bottom)
            saved_top = 0;
        wrap = saved_wrap = false;
        width = w;
        height = h;
        cells = grid;
        saved = grid + area;
        dirty = damage;
        ++activity;
    }

    constexpr bool continued(unsigned at) const {
        return wide_cells && at < width * height && at % width && scalar(cells[at]) == continuation;
    }

    constexpr void clear(unsigned begin, unsigned end) {
        if (continued(begin))
            --begin;
        if (continued(end))
            ++end;
        for (unsigned i = begin; i < end; ++i) {
            cells[i] = styled_cell(' ');
            dirty[i / width] = true;
        }
    }

    /** Scroll an inclusive region; preserve rows outside the selected region. */
    void scroll(unsigned first, unsigned last, unsigned count, bool down, bool capture = false) {
        const unsigned rows = last - first + 1;
        if (count > rows)
            count = rows;
        if (capture && !alternate && save_history && !first && last + 1 == height)
            for (unsigned y = 0; y < count; ++y)
                save_history(history_context, cells + y * width, width,
                             wrapped(cells[(y + 1) * width - 1]));
        if (down) {
            for (unsigned i = (last + 1) * width; i-- > (first + count) * width;)
                cells[i] = cells[i - count * width];
            clear(first * width, (first + count) * width);
        } else {
            for (unsigned i = first * width; i < (last + 1 - count) * width; ++i)
                cells[i] = cells[i + count * width];
            clear((last + 1 - count) * width, (last + 1) * width);
        }
        for (unsigned i = first; i <= last; ++i)
            dirty[i] = true;
    }

    void newline() {
        if (row == bottom)
            scroll(top, bottom, 1, false, true);
        else if (row + 1 < height)
            ++row;
    }

    void save_cursor() {
        cursor_row = row;
        cursor_column = column;
        cursor_attribute = attribute;
        cursor_bold = bold;
        cursor_reverse = reverse;
    }

    void restore_cursor() {
        row = cursor_row;
        column = cursor_column;
        attribute = cursor_attribute;
        bold = cursor_bold;
        reverse = cursor_reverse;
        wrap = false;
    }

    unsigned arg(unsigned i, unsigned fallback = 1) const {
        return i <= parameter && params[i] ? params[i] : fallback;
    }

    void command(uint8_t c) {
        const unsigned position = row * width + column;
        if (intermediate) {
            // DECSCUSR: CSI Ps SP q. Unsupported intermediate sequences never
            // leak their final byte into the text stream or alter cursor state.
            if (intermediate == ' ' && c == 'q' && !private_mode && parameter == 0 &&
                params[0] <= 6) {
                const auto style = params[0];
                cursor_shape = style <= 2   ? TU_CURSOR_BLOCK
                               : style <= 4 ? TU_CURSOR_UNDERLINE
                                            : TU_CURSOR_BAR;
                cursor_blink = style == 0 || (style & 1);
            }
            return;
        }
        if (private_mode) {
            if (c != 'h' && c != 'l')
                return;
            for (unsigned i = 0; i <= parameter; ++i) {
                const unsigned mode = params[i];
                if (mode == 1)
                    application_cursor = c == 'h';
                if (mode == 1000 || mode == 1002 || mode == 1003) {
                    if (c == 'h')
                        mouse_mode = mode;
                    else if (mouse_mode == mode)
                        mouse_mode = 0;
                }
                if (mode == 1006)
                    sgr_mouse = c == 'h';
                if (mode == 2004)
                    bracketed_paste = c == 'h';
            }
            if (params[0] == 12)
                cursor_blink = c == 'h';
            if (params[0] == 25)
                visible = c == 'h';
            if (params[0] == 1049 && alternate != (c == 'h')) {
                if (c == 'h') {
                    for (unsigned i = 0; i < width * height; ++i)
                        saved[i] = cells[i];
                    saved_shape = cursor_shape;
                    saved_blink = cursor_blink;
                    saved_visible = visible;
                    saved_row = row;
                    saved_column = column;
                    saved_top = top;
                    saved_bottom = bottom;
                    saved_attribute = attribute;
                    saved_bold = bold;
                    saved_reverse = reverse;
                    saved_wrap = wrap;
                    row = column = 0;
                    top = 0;
                    bottom = height - 1;
                    clear(0, width * height);
                } else {
                    for (unsigned i = 0; i < width * height; ++i)
                        cells[i] = saved[i];
                    cursor_shape = saved_shape;
                    cursor_blink = saved_blink;
                    visible = saved_visible;
                    row = saved_row;
                    column = saved_column;
                    top = saved_top;
                    bottom = saved_bottom;
                    attribute = saved_attribute;
                    bold = saved_bold;
                    reverse = saved_reverse;
                    wrap = saved_wrap;
                }
                alternate = c == 'h';
                for (unsigned y = 0; y < height; ++y)
                    dirty[y] = true;
            }
            return;
        }
        switch (c) {
        case 'H':
        case 'f':
            row = arg(0) > height ? height - 1 : arg(0) - 1;
            column = arg(1) > width ? width - 1 : arg(1) - 1;
            break;
        case 'A':
            row = arg(0) > row ? 0 : row - arg(0);
            break;
        case 'B':
            row = row + arg(0) >= height ? height - 1 : row + arg(0);
            break;
        case 'C':
            column = column + arg(0) >= width ? width - 1 : column + arg(0);
            break;
        case 'D':
            column = arg(0) > column ? 0 : column - arg(0);
            break;
        case 'G':
            column = arg(0) > width ? width - 1 : arg(0) - 1;
            break;
        case 'd':
            row = arg(0) > height ? height - 1 : arg(0) - 1;
            break;
        case 'E':
            row = row + arg(0) >= height ? height - 1 : row + arg(0);
            column = 0;
            break;
        case 'F':
            row = arg(0) > row ? 0 : row - arg(0);
            column = 0;
            break;
        case 'r': {
            const auto first = arg(0) - 1, last = arg(1, height) - 1;
            if (first < last && last < height) {
                top = first;
                bottom = last;
                row = column = 0;
            }
            break;
        }
        case 's':
            save_cursor();
            break;
        case 'u':
            restore_cursor();
            break;
        case 'L':
        case 'M':
            if (row >= top && row <= bottom)
                scroll(row, bottom, arg(0), c == 'L');
            break;
        case 'S':
        case 'T':
            scroll(top, bottom, arg(0), c == 'T');
            break;
        case '@':
        case 'P':
        case 'X': {
            const auto remaining = width - column;
            const auto count = arg(0) < remaining ? arg(0) : remaining;
            const auto end = (row + 1) * width;
            if (c == '@') {
                if (continued(position))
                    clear(position, position + 1);
                if (continued(end - count))
                    clear(end - count, end - count + 1);
                for (unsigned i = end; i-- > position + count;)
                    cells[i] = cells[i - count];
                clear(position, position + count);
            } else if (c == 'P') {
                if (continued(position))
                    clear(position, position + 1);
                if (continued(position + count))
                    clear(position + count, position + count + 1);
                for (unsigned i = position; i < end - count; ++i)
                    cells[i] = cells[i + count];
                for (unsigned i = end - count; i < end; ++i)
                    cells[i] = styled_cell(' ');
            } else
                clear(position, position + count);
            dirty[row] = true;
            break;
        }
        case 'J':
            if (params[0] == 2)
                clear(0, width * height);
            else if (!params[0])
                clear(position, width * height);
            else if (params[0] == 1)
                clear(0, position + 1);
            break;
        case 'K':
            if (params[0] == 2)
                clear(row * width, (row + 1) * width);
            else if (!params[0])
                clear(position, (row + 1) * width);
            else if (params[0] == 1)
                clear(row * width, position + 1);
            break;
        case 'm':
            apply_colors();
            break;
        case 'b':
            if constexpr (graphical) {
                const unsigned count = arg(0);
                for (unsigned i = 0; i < count; ++i)
                    put_unicode(last_printed);
            }
            break;
        default:
            break;
        }
    }

    void apply_colors() {
        constexpr unsigned vga[]{0, 4, 2, 6, 1, 5, 3, 7};
        const auto set_foreground = [&](unsigned color) {
            attribute = (attribute & ~uint64_t(color_mask)) | color;
        };
        const auto set_background = [&](unsigned color) {
            attribute = (attribute & color_mask) | (uint64_t(color) << ColorBits);
        };
        const auto set_extended = [&](unsigned p, unsigned color) {
            if (p == 38)
                set_foreground(color);
            else
                set_background(color);
        };
        const auto set_rgb = [&](unsigned p, unsigned first) {
            if constexpr (graphical) {
                const auto r = params[first], g = params[first + 1], b = params[first + 2];
                if ((r | g | b) <= 255 && (supplied_fields >> first & 7) == 7)
                    set_extended(p, direct_color | r << 16 | g << 8 | b);
            }
        };
        for (unsigned i = 0; i <= parameter; ++i) {
            const unsigned p = params[i];
            unsigned end = i;
            while (end < parameter && (colon_fields & (1u << (end + 1))))
                ++end;
            if (end != i) {
                const unsigned count = end - i;
                // ISO 8613-6 RGB includes a color-space field. The shorter
                // colon form and an omitted or zero color-space field use RGB.
                if (p == 38 || p == 48) {
                    if (params[i + 1] == 5 && count == 2 && params[end] <= 255 &&
                        (supplied_fields & (1u << end)))
                        set_extended(p, params[end]);
                    if (params[i + 1] == 2 && (count == 4 || (count == 5 && !params[i + 2])))
                        set_rgb(p, end - 2);
                }
                i = end;
                continue;
            }
            if (p == 38 || p == 48) {
                // A legacy semicolon form reserves the following fields even
                // when a component is invalid or the physical VT ignores RGB.
                if (i == parameter)
                    break;
                const unsigned mode = params[++i];
                if (mode == 5 && i < parameter) {
                    const unsigned color = params[++i];
                    if constexpr (graphical)
                        if (color <= 255 && (supplied_fields & (1u << i)))
                            set_extended(p, color);
                } else if (mode == 2 && parameter - i >= 3) {
                    set_rgb(p, i + 1);
                    i += 3;
                } else
                    break;
            } else if (!p) {
                attribute = 7;
                reverse = bold = false;
            } else if (p == 7)
                reverse = true;
            else if (p == 27)
                reverse = false;
            else if (p == 1 || p == 22) {
                if constexpr (graphical)
                    bold = p == 1;
                else
                    attribute = p == 1 ? attribute | 8 : attribute & ~8u;
            } else if (p == 39)
                set_foreground(7);
            else if (p == 49)
                set_background(0);
            else if (p >= 30 && p <= 37)
                set_foreground(graphical ? p - 30 : (attribute & 8) | vga[p - 30]);
            else if (p >= 40 && p <= 47)
                set_background(graphical ? p - 40 : vga[p - 40]);
            else if (p >= 90 && p <= 97)
                set_foreground(8 + (graphical ? p - 90 : vga[p - 90]));
            else if (graphical && p >= 100 && p <= 107)
                set_background(p - 92);
        }
    }

    void put(uint32_t scalar) {
        if constexpr (graphical)
            if (scalar != continuation)
                last_printed = scalar;
        if (wrap) {
            if (wide_cells)
                mark_wrapped(cells[(row + 1) * width - 1]);
            column = 0;
            newline();
        }
        const unsigned at = row * width + column;
        if (wide_cells && (continued(at + 1) || (scalar != continuation && continued(at))))
            clear(at, at + 1);
        cells[at] = styled_cell(scalar);
        dirty[row] = true;
        wrap = column == width - 1;
        if (!wrap)
            ++column;
    }

    void put_unicode(uint32_t scalar) {
        const auto columns = tunix::unicode::column_width(scalar, true);
        if (columns == 0) {
            if (column || wrap) {
                unsigned at = row * width + column - !wrap;
                if (continued(at))
                    --at;
                const auto cell = cells[at];
                uint32_t combined = compose ? compose(ScreenCells::scalar(cell), scalar) : 0;
                if constexpr (graphical) {
                    if ((scalar == 0xfe0e || scalar == 0xfe0f) && ScreenCells::scalar(cell) != ' ')
                        combined = ScreenCells::scalar(cell) |
                                   (scalar == 0xfe0f ? emoji_presentation : text_presentation);
                }
                if (combined) {
                    cells[at] = make_cell(
                        combined | (character(cell) & (soft_wrap | bold_glyph | bold_background)),
                        colors(cell));
                    dirty[row] = true;
                }
            }
            return;
        }
        if (columns == 2 && width >= 2) {
            // Keep both placeholder cells together, including at the right margin.
            if (wrap || column == width - 1) {
                if (wide_cells)
                    mark_wrapped(cells[(row + 1) * width - 1]);
                column = 0;
                newline();
                wrap = false;
            }
            put(wide_cells ? scalar : 0xfffd);
            put(wide_cells ? continuation : ' ');
        } else {
            put(columns == 1 ? scalar : 0xfffd);
        }
    }

    // Return false when a byte following an incomplete sequence must be
    // processed again as a lead, ASCII text, or a terminal control.
    bool utf8_continue(uint8_t byte) {
        if (byte < utf8_min || byte > utf8_max) {
            utf8_remaining = 0;
            put(0xfffd);
            return false;
        }
        utf8_min = 0x80;
        utf8_max = 0xbf;
        utf8_scalar = (utf8_scalar << 6) | (byte & 0x3f);
        if (--utf8_remaining == 0)
            put_unicode(utf8_scalar);
        return true;
    }

    void utf8_start(uint8_t byte) {
        if (byte < 0xc2 || byte > 0xf4) {
            put(0xfffd);
            return;
        }
        utf8_remaining = byte < 0xe0 ? 1 : byte < 0xf0 ? 2 : 3;
        utf8_scalar = byte & (0x7f >> (utf8_remaining + 1));
        utf8_min = byte == 0xe0 ? 0xa0 : byte == 0xf0 ? 0x90 : 0x80;
        utf8_max = byte == 0xed ? 0x9f : byte == 0xf4 ? 0x8f : 0xbf;
    }

    void feed(const uint8_t* bytes, size_t size) {
        if (size)
            ++activity;
        for (size_t i = 0; i < size; ++i) {
            const auto c = bytes[i];
            // OSC, DCS and related strings may contain arbitrary bytes. Eat
            // the string without buffering it until its terminator or cancel.
            if constexpr (graphical) {
                if (state >= 3) {
                    if (state == 5 || c == 0x18 || c == 0x1a || c == 7 || (state == 4 && c == '\\'))
                        state = 0;
                    else
                        state = c == 27 ? 4 : 3;
                    continue;
                }
            }
            if (utf8_remaining && utf8_continue(c))
                continue;
            if (c == 27) {
                state = 1;
                length = 0;
                continue;
            }
            if (state == 1) {
                state = c == '[' ? 2 : 0;
                if constexpr (graphical) {
                    if (c == ']' || c == 'P' || c == '^' || c == '_')
                        state = 3;
                    else if (c == '(' || c == ')' || c == '*' || c == '+')
                        state = 5;
                }
                if (c == 'c') {
                    const auto revision = activity;
                    initialize(width, height, cells, dirty);
                    activity = revision;
                } else if (c == '7')
                    save_cursor();
                else if (c == '8')
                    restore_cursor();
                else if (c == 'M') {
                    if (row == top)
                        scroll(top, bottom, 1, true);
                    else if (row)
                        --row;
                } else if (c == 'D' || c == 'E') {
                    if (c == 'E')
                        column = 0;
                    newline();
                }
                if (!graphical || state != 2)
                    wrap = false;
                parameter = 0;
                colon_fields = supplied_fields = 0;
                private_mode = false;
                intermediate = 0;
                invalid_csi = false;
                for (auto& p : params)
                    p = 0;
                continue;
            }
            if (state == 2) {
                if (++length > 64) {
                    state = 0;
                    continue;
                }
                if (c == '?' && length == 1) {
                    private_mode = true;
                    continue;
                }
                // Consume unsupported private prefixes through the final byte.
                if (c >= 0x3c && c <= 0x3f) {
                    invalid_csi = true;
                    continue;
                }
                if (c >= '0' && c <= '9') {
                    if (intermediate)
                        invalid_csi = true;
                    supplied_fields |= 1u << parameter;
                    params[parameter] =
                        params[parameter] < 10000 ? params[parameter] * 10 + c - '0' : 10000;
                    continue;
                }
                if (c == ';' || c == ':') {
                    if (intermediate || (c == ':' && !graphical) ||
                        parameter + 1 == sizeof(params) / sizeof(params[0]))
                        invalid_csi = true;
                    else {
                        ++parameter;
                        if (c == ':')
                            colon_fields |= 1u << parameter;
                    }
                    continue;
                }
                if (c >= 0x20 && c <= 0x2f) {
                    if (intermediate)
                        invalid_csi = true;
                    intermediate = c;
                    continue;
                }
                if (c >= 0x40 && c <= 0x7e) {
                    if (!invalid_csi && (!colon_fields || (c == 'm' && !private_mode)))
                        command(c);
                    if (!(private_mode && params[0] == 1049 && c == 'l') &&
                        !(graphical && c == 'm'))
                        wrap = false;
                }
                state = 0;
                continue;
            }
            if (c == '\r') {
                column = 0;
                wrap = false;
            } else if (c == '\n') {
                newline();
                wrap = false;
            } else if (c == '\b') {
                if (column)
                    --column;
                wrap = false;
            } else if (c == '\t') {
                column = (column + 8) & ~7u;
                if (column >= width)
                    column = width - 1;
            } else if (c >= 128) {
                utf8_start(c);
            } else if (c >= 32 && c != 127) {
                put(c);
            }
        }
    }
};

using Screen = ScreenCells<tunix_terminal_cell, 4>;
using GraphicalScreen = ScreenCells<GraphicalCell, 25>;
}
