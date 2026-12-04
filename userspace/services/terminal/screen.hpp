#pragma once
#include <stdint.h>
#include <tunix/terminal_cursor.h>
#include <stddef.h>
#include <tunix/terminal_cell.h>
#include "../../libc/unicode_properties.hpp"

namespace terminal_service {
/** Owner-confined virtual console, described by the `tunix` terminfo entry.
 * Unicode cells, VGA-compatible attributes and the boot display viewport. Parser
 * state survives arbitrary write boundaries; all coordinates stay bounded.
 * See docs/terminal-screen.md for the application-facing capability contract. */
struct Screen {
    unsigned width{}, height{};
    tunix_terminal_cell *cells{}, *saved{};
    unsigned row = 0, column = 0, saved_row = 0, saved_column = 0;
    unsigned cursor_row = 0, cursor_column = 0, top = 0, bottom = height - 1;
    unsigned saved_top = 0, saved_bottom = height - 1;
    uint8_t cursor_attribute = 7;
    uint8_t saved_attribute = 7;
    bool cursor_reverse = false;
    bool saved_reverse = false, saved_wrap = false;
    unsigned params[8]{}, parameter = 0, length = 0;
    uint8_t attribute = 7, state = 0, intermediate = 0;
    unsigned cursor_shape = TU_CURSOR_UNDERLINE, saved_shape = TU_CURSOR_UNDERLINE;
    bool cursor_blink = true, saved_blink = true, saved_visible = true, invalid_csi = false;
    uint64_t activity = 0; ///< Output activity restarts the visible blink phase.
    bool private_mode = false, visible = true, alternate = false, wrap = false;
    bool reverse = false;
    bool* dirty{};
    uint32_t utf8_scalar{};
    uint8_t utf8_remaining{};
    uint8_t utf8_min = 0x80, utf8_max = 0xbf;

    constexpr uint8_t cell_attribute() const {
        // Store logical colors separately so repeated SGR 7 is idempotent and
        // later color changes continue to apply while reverse video is active.
        return reverse ? uint8_t((attribute << 4) | (attribute >> 4)) : attribute;
    }

    // Storage belongs to the VT and survives terminal reset and alternate-screen switches.
    void initialize(unsigned w, unsigned h, tunix_terminal_cell* grid, bool* damage) {
        *this = Screen{};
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
    void resize(unsigned w, unsigned h, tunix_terminal_cell* grid, bool* damage) {
        const auto area = size_t(w) * h;
        for (unsigned y = 0; y < h; ++y) {
            damage[y] = true;
            for (unsigned x = 0; x < w; ++x) {
                const auto to = size_t(y) * w + x;
                const auto from = size_t(y) * width + x;
                const auto blank = tunix_make_terminal_cell(' ', cell_attribute());
                grid[to] = y < height && x < width ? cells[from] : blank;
                grid[area + to] = alternate && y < height && x < width ? saved[from] : blank;
            }
        }
        auto clamp = [](unsigned& n, unsigned limit) { if (n >= limit) n = limit - 1; };
        clamp(row, h); clamp(saved_row, h); clamp(cursor_row, h);
        clamp(column, w); clamp(saved_column, w); clamp(cursor_column, w);
        if (bottom == height - 1) bottom = h - 1;
        if (saved_bottom == height - 1) saved_bottom = h - 1;
        clamp(bottom, h); clamp(saved_bottom, h);
        if (top >= bottom) top = 0;
        if (saved_top >= saved_bottom) saved_top = 0;
        wrap = saved_wrap = false;
        width = w;
        height = h;
        cells = grid;
        saved = grid + area;
        dirty = damage;
        ++activity;
    }

    constexpr void clear(unsigned begin, unsigned end) {
        for (unsigned i = begin; i < end; ++i) {
            cells[i] = tunix_make_terminal_cell(' ', cell_attribute());
            dirty[i / width] = true;
        }
    }

    /** Scroll an inclusive region; preserve rows outside the selected region. */
    void scroll(unsigned first, unsigned last, unsigned count, bool down) {
        const unsigned rows = last - first + 1;
        if (count > rows)
            count = rows;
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
            scroll(top, bottom, 1, false);
        else if (row + 1 < height)
            ++row;
    }

    void save_cursor() {
        cursor_row = row;
        cursor_column = column;
        cursor_attribute = attribute;
        cursor_reverse = reverse;
    }

    void restore_cursor() {
        row = cursor_row;
        column = cursor_column;
        attribute = cursor_attribute;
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
                for (unsigned i = end; i-- > position + count;)
                    cells[i] = cells[i - count];
                clear(position, position + count);
            } else if (c == 'P') {
                for (unsigned i = position; i < end - count; ++i)
                    cells[i] = cells[i + count];
                clear(end - count, end);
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
        case 'm': {
            constexpr uint8_t colors[] = {0, 4, 2, 6, 1, 5, 3, 7};
            for (unsigned i = 0; i <= parameter; ++i) {
                const auto p = params[i];
                if (!p) {
                    attribute = 7;
                    reverse = false;
                } else if (p == 7)
                    reverse = true;
                else if (p == 27)
                    reverse = false;
                else if (p == 1)
                    attribute |= 8;
                else if (p == 22)
                    attribute &= ~8;
                else if (p == 39)
                    attribute = (attribute & 0xf0) | 7;
                else if (p == 49)
                    attribute &= 15;
                else if (p >= 30 && p <= 37)
                    attribute = (attribute & 0xf8) | colors[p - 30];
                else if (p >= 40 && p <= 47)
                    attribute = (attribute & 15) | (colors[p - 40] << 4);
                else if (p >= 90 && p <= 97)
                    attribute = (attribute & 0xf0) | colors[p - 90] | 8;
            }
            break;
        }
        default:
            break;
        }
    }

    void put(uint32_t scalar) {
        if (wrap) {
            column = 0;
            newline();
        }
        cells[row * width + column] = tunix_make_terminal_cell(scalar, cell_attribute());
        dirty[row] = true;
        wrap = column == width - 1;
        if (!wrap)
            ++column;
    }

    void put_unicode(uint32_t scalar) {
        const auto columns = tunix::unicode::column_width(scalar, true);
        if (columns == 0)
            return;
        if (columns == 2 && width >= 2) {
            // Keep both placeholder cells together, including at the right margin.
            if (wrap || column == width - 1) {
                column = 0;
                newline();
                wrap = false;
            }
            put(0xfffd);
            put(' ');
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
            if (utf8_remaining && utf8_continue(c))
                continue;
            if (c == 27) {
                state = 1;
                length = 0;
                continue;
            }
            if (state == 1) {
                state = c == '[' ? 2 : 0;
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
                    if (c == 'E') column = 0;
                    newline();
                }
                wrap = false;
                parameter = 0;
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
                if (c >= '0' && c <= '9') {
                    if (intermediate)
                        invalid_csi = true;
                    params[parameter] =
                        params[parameter] < 10000 ? params[parameter] * 10 + c - '0' : 10000;
                    continue;
                }
                if (c == ';' && parameter < 7) {
                    if (intermediate)
                        invalid_csi = true;
                    ++parameter;
                    continue;
                }
                if (c >= 0x20 && c <= 0x2f) {
                    if (intermediate)
                        invalid_csi = true;
                    intermediate = c;
                    continue;
                }
                if (c >= 0x40 && c <= 0x7e) {
                    if (!invalid_csi)
                        command(c);
                    if (!(private_mode && params[0] == 1049 && c == 'l'))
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
}
