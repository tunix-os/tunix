#include "../userspace/services/terminal/cursor.hpp"
#include <cassert>
#include <cstring>
struct Screen : terminal_service::Screen {
    uint16_t grid[4000]{};
    bool damage[25]{};
    Screen() { initialize(80, 25, grid, damage); }
};

void feed(Screen& s, const char* text) {
    s.feed(reinterpret_cast<const uint8_t*>(text), strlen(text));
}

int main() {
    Screen s;
    feed(s, "hello\033[2;3H!");
    assert((s.cells[82] & 255) == '!' && s.row == 1 && s.column == 3);
    feed(s, "\033[31mR\033[0m");
    assert((s.cells[83] >> 8) == 4);
    feed(s, "\033[?1049h\033[2Jnew\033[?25l");
    assert(s.alternate && !s.visible && (s.cells[0] & 255) == 'n');
    feed(s, "\033[?25h\033[?1049l");
    assert(!s.alternate && s.visible && (s.cells[0] & 255) == 'h');
    feed(s, "\033[");
    feed(s, "999999999;99999999H");
    assert(s.row == 24 && s.column == 79);
    feed(s, "xY");
    assert(s.row == 24 && s.column == 1 && (s.cells[1920] & 255) == 'Y');
    feed(s, "\033[H\033[2J");
    for (unsigned i = 0; i < s.width * s.height; ++i)
        assert((s.cells[i] & 255) == ' ');
    // Every byte boundary may be a separate service output packet.
    const char* sequence = "\033[10;20H\033[92mZ\033[K";
    for (const char* p = sequence; *p; ++p)
        s.feed(reinterpret_cast<const uint8_t*>(p), 1);
    assert((s.cells[9 * 80 + 19] >> 8) == 10 && (s.cells[9 * 80 + 19] & 255) == 'Z');
    Screen highlighted;
    feed(highlighted, "\033[7mA\033[7mB\033[31mC\033[27mD\033[7;0mE");
    assert((highlighted.cells[0] >> 8) == 0x70);
    assert((highlighted.cells[1] >> 8) == 0x70);
    assert((highlighted.cells[2] >> 8) == 0x40);
    assert((highlighted.cells[3] >> 8) == 0x04);
    assert((highlighted.cells[4] >> 8) == 0x07);
    // A curses window scroll must preserve neighboring rows and the prompt.
    Screen window;
    feed(window, "header\033[2;1Hfirst\033[3;1Hsecond\033[4;1Hfooter");
    feed(window, "\033[2;3r\033[3;1H\033D");
    assert((window.cells[0] & 255) == 'h' && (window.cells[80] & 255) == 's');
    assert((window.cells[160] & 255) == ' ' && (window.cells[240] & 255) == 'f');
    feed(window, "\033[2;1H\033M");
    assert((window.cells[80] & 255) == ' ' && (window.cells[160] & 255) == 's');
    feed(window, "\033[2;1Habcd\033[2;2H\033[2@XY\033[1P");
    assert((window.cells[80] & 255) == 'a' && (window.cells[81] & 255) == 'X' &&
           (window.cells[82] & 255) == 'Y' && (window.cells[83] & 255) == 'c');
    feed(window, "\033[31m\0337\033[H\033[0m\0338Z");
    assert(window.row == 1 && (window.cells[83] & 255) == 'Z' &&
           (window.cells[83] >> 8) == 4);
    feed(window, "\033[999999L\033[999999P\033[999999X\033[r");
    assert(window.top == 0 && window.bottom == 24);
    Screen cursor;
    terminal_service::CursorBlink blink;
    assert(cursor.cursor_shape == TU_CURSOR_UNDERLINE && cursor.cursor_blink);
    assert(blink.position(cursor, 100) == 0);
    assert(blink.next_phase == 500000100);
    assert(blink.position(cursor, 500000100) == 2000);
    assert(blink.position(cursor, 1000000100) == 0);
    feed(cursor, "x");
    assert(blink.position(cursor, 1500000100) == 1);
    feed(cursor, "\033[2 q");
    assert(cursor.cursor_shape == TU_CURSOR_BLOCK && !cursor.cursor_blink);
    assert(blink.position(cursor, 9000000000) == 1);
    assert(blink.next_phase == UINT64_MAX);
    for (unsigned style = 0; style <= 6; ++style) {
        char sequence[] = "\033[0 q";
        sequence[2] += style;
        for (const char* c = sequence; *c; ++c)
            cursor.feed(reinterpret_cast<const uint8_t*>(c), 1);
        assert(cursor.cursor_blink == (style == 0 || (style & 1)));
        assert(cursor.cursor_shape == (style <= 2   ? TU_CURSOR_BLOCK
                                       : style <= 4 ? TU_CURSOR_UNDERLINE
                                                    : TU_CURSOR_BAR));
    }
    feed(cursor, "\033[3 q\033[?1049h\033[2 q\033[?25l\033[?1049l");
    assert(cursor.visible && cursor.cursor_blink && cursor.cursor_shape == TU_CURSOR_UNDERLINE);
    feed(cursor, "\033[7 q\033[1;2 q\033[2  q");
    assert(cursor.cursor_shape == TU_CURSOR_UNDERLINE);
    feed(cursor, "\033[?12l");
    assert(!cursor.cursor_blink);
    feed(cursor, "\033[?25l");
    assert(blink.position(cursor, 9500000000) == 2000);
    feed(cursor, "\033c");
    assert(cursor.visible && cursor.cursor_blink && cursor.cursor_shape == TU_CURSOR_UNDERLINE);
    uint32_t random = 7;
    for (unsigned i = 0; i < 100000; ++i) {
        random = random * 1664525 + 1013904223;
        auto c = uint8_t(random >> 24);
        s.feed(&c, 1);
        assert(s.row < 25 && s.column < 80 && s.parameter < 8 && s.top < s.bottom && s.bottom < 25);
    }
}
