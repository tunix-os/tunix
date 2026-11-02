#pragma once
#include <stdint.h>
#include <stddef.h>

namespace terminal_service {
// Bounded terminal state belongs to the service, never the display driver.
// ASCII cells, VGA-compatible attributes, fixed 80x25 initial viewport.
struct Screen {
    static constexpr unsigned width = 80, height = 25;
    uint16_t cells[2000]{}, saved[2000]{};
    unsigned row = 0, column = 0, saved_row = 0, saved_column = 0;
    unsigned params[8]{}, parameter = 0, length = 0;
    uint8_t attribute = 7, state = 0;
    bool private_mode = false, visible = true, alternate = false, wrap = false;
    bool reverse = false;
    bool dirty[25]{};

    constexpr uint8_t cell_attribute() const {
        // Store logical colors separately so repeated SGR 7 is idempotent and
        // later color changes continue to apply while reverse video is active.
        return reverse ? uint8_t((attribute << 4) | (attribute >> 4)) : attribute;
    }

    constexpr Screen() {
        clear(0, 2000);
    }

    constexpr void clear(unsigned begin, unsigned end) {
        for (unsigned i = begin; i < end; ++i) {
            cells[i] = uint16_t(cell_attribute()) << 8 | ' ';
            dirty[i / width] = true;
        }
    }

    void newline() {
        if (++row < height)
            return;
        row = height - 1;
        for (unsigned i = 0; i < 1920; ++i)
            cells[i] = cells[i + width];
        clear(1920, 2000);
        for (auto& d : dirty)
            d = true;
    }

    unsigned arg(unsigned i, unsigned fallback = 1) const {
        return i <= parameter && params[i] ? params[i] : fallback;
    }

    void command(uint8_t c) {
        const unsigned position = row * width + column;
        if (private_mode) {
            if (c != 'h' && c != 'l')
                return;
            if (params[0] == 25)
                visible = c == 'h';
            if (params[0] == 1049 && alternate != (c == 'h')) {
                if (c == 'h') {
                    for (unsigned i = 0; i < 2000; ++i)
                        saved[i] = cells[i];
                    saved_row = row;
                    saved_column = column;
                    row = column = 0;
                    clear(0, 2000);
                } else {
                    for (unsigned i = 0; i < 2000; ++i)
                        cells[i] = saved[i];
                    row = saved_row;
                    column = saved_column;
                }
                alternate = c == 'h';
                for (auto& d : dirty)
                    d = true;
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
        case 'J':
            if (params[0] == 2)
                clear(0, 2000);
            else if (!params[0])
                clear(position, 2000);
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

    void feed(const uint8_t* bytes, size_t size) {
        for (size_t i = 0; i < size; ++i) {
            const auto c = bytes[i];
            if (c == 27) {
                state = 1;
                length = 0;
                continue;
            }
            if (state == 1) {
                state = c == '[' ? 2 : 0;
                parameter = 0;
                private_mode = false;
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
                    params[parameter] =
                        params[parameter] < 10000 ? params[parameter] * 10 + c - '0' : 10000;
                    continue;
                }
                if (c == ';' && parameter < 7) {
                    ++parameter;
                    continue;
                }
                if (c >= 0x40 && c <= 0x7e) {
                    command(c);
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
            } else if (c >= 32 && c != 127) {
                if (wrap) {
                    column = 0;
                    newline();
                    wrap = false;
                }
                cells[row * width + column] = uint16_t(cell_attribute()) << 8 | (c < 128 ? c : '?');
                dirty[row] = true;
                if (column == width - 1)
                    wrap = true;
                else
                    ++column;
            }
        }
    }
};
}
