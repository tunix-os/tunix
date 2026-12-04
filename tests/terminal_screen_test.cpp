#include "../userspace/services/terminal/cursor.hpp"
#include <cassert>
#include <cstring>
struct Screen : terminal_service::Screen {
    tunix_terminal_cell grid[4000]{};
    bool damage[25]{};
    Screen() { initialize(80, 25, grid, damage); }
};

void feed(Screen& s, const char* text) {
    s.feed(reinterpret_cast<const uint8_t*>(text), strlen(text));
}

int main() {
    Screen s;
    feed(s, "hello\033[2;3H!");
    assert((tunix_terminal_cell_scalar(s.cells[82])) == '!' && s.row == 1 && s.column == 3);
    feed(s, "\033[31mR\033[0m");
    assert((tunix_terminal_cell_attribute(s.cells[83])) == 4);
    feed(s, "\033[?1049h\033[2Jnew\033[?25l");
    assert(s.alternate && !s.visible && (tunix_terminal_cell_scalar(s.cells[0])) == 'n');
    feed(s, "\033[?25h\033[?1049l");
    assert(!s.alternate && s.visible && (tunix_terminal_cell_scalar(s.cells[0])) == 'h');
    feed(s, "\033[");
    feed(s, "999999999;99999999H");
    assert(s.row == 24 && s.column == 79);
    feed(s, "xY");
    assert(s.row == 24 && s.column == 1 && (tunix_terminal_cell_scalar(s.cells[1920])) == 'Y');
    feed(s, "\033[H\033[2J");
    for (unsigned i = 0; i < s.width * s.height; ++i)
        assert((tunix_terminal_cell_scalar(s.cells[i])) == ' ');
    // Every byte boundary may be a separate service output packet.
    const char* sequence = "\033[10;20H\033[92mZ\033[K";
    for (const char* p = sequence; *p; ++p)
        s.feed(reinterpret_cast<const uint8_t*>(p), 1);
    assert((tunix_terminal_cell_attribute(s.cells[9 * 80 + 19])) == 10 && (tunix_terminal_cell_scalar(s.cells[9 * 80 + 19])) == 'Z');
    Screen highlighted;
    feed(highlighted, "\033[7mA\033[7mB\033[31mC\033[27mD\033[7;0mE");
    assert((tunix_terminal_cell_attribute(highlighted.cells[0])) == 0x70);
    assert((tunix_terminal_cell_attribute(highlighted.cells[1])) == 0x70);
    assert((tunix_terminal_cell_attribute(highlighted.cells[2])) == 0x40);
    assert((tunix_terminal_cell_attribute(highlighted.cells[3])) == 0x04);
    assert((tunix_terminal_cell_attribute(highlighted.cells[4])) == 0x07);
    // A curses window scroll must preserve neighboring rows and the prompt.
    Screen window;
    feed(window, "header\033[2;1Hfirst\033[3;1Hsecond\033[4;1Hfooter");
    feed(window, "\033[2;3r\033[3;1H\033D");
    assert((tunix_terminal_cell_scalar(window.cells[0])) == 'h' && (tunix_terminal_cell_scalar(window.cells[80])) == 's');
    assert((tunix_terminal_cell_scalar(window.cells[160])) == ' ' && (tunix_terminal_cell_scalar(window.cells[240])) == 'f');
    feed(window, "\033[2;1H\033M");
    assert((tunix_terminal_cell_scalar(window.cells[80])) == ' ' && (tunix_terminal_cell_scalar(window.cells[160])) == 's');
    feed(window, "\033[2;1Habcd\033[2;2H\033[2@XY\033[1P");
    assert((tunix_terminal_cell_scalar(window.cells[80])) == 'a' && (tunix_terminal_cell_scalar(window.cells[81])) == 'X' &&
           (tunix_terminal_cell_scalar(window.cells[82])) == 'Y' && (tunix_terminal_cell_scalar(window.cells[83])) == 'c');
    feed(window, "\033[31m\0337\033[H\033[0m\0338Z");
    assert(window.row == 1 && (tunix_terminal_cell_scalar(window.cells[83])) == 'Z' &&
           (tunix_terminal_cell_attribute(window.cells[83])) == 4);
    feed(window, "\033[999999L\033[999999P\033[999999X\033[r");
    assert(window.top == 0 && window.bottom == 24);
    // Resize within the alternate screen while a UTF-8 sequence is pending.
    // Both the primary text and the in-progress parser must survive.
    Screen resized;
    feed(resized, "primary\033[?1049hSECOND\xc3");
    tunix_terminal_cell small[4 * 3 * 2];
    bool small_dirty[3]{};
    resized.resize(4, 3, small, small_dirty);
    assert(resized.column < 4 && resized.row < 3 && resized.bottom == 2);
    assert(small_dirty[0] && small_dirty[1] && small_dirty[2]);
    feed(resized, "\xa9");
    assert(tunix_terminal_cell_scalar(small[3]) == 0xe9);
    feed(resized, "\033[?1049l");
    assert(tunix_terminal_cell_scalar(small[0]) == 'p' && tunix_terminal_cell_scalar(small[3]) == 'm');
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
    Screen utf8;
    feed(utf8, "\xc3");
    assert(utf8.column == 0);
    feed(utf8, "\xa9├──e\xcc\x81!");
    assert(utf8.column == 6 && tunix_terminal_cell_scalar(utf8.cells[0]) == 0xe9 &&
           tunix_terminal_cell_scalar(utf8.cells[1]) == 0x251c &&
           tunix_terminal_cell_scalar(utf8.cells[5]) == '!');
    feed(utf8, "\xe2\x82\033[31mZ");
    assert(tunix_terminal_cell_scalar(utf8.cells[6]) == 0xfffd &&
           tunix_terminal_cell_scalar(utf8.cells[7]) == 'Z' &&
           tunix_terminal_cell_attribute(utf8.cells[7]) == 4);
    feed(utf8, "\033[2;80H界x");
    assert(utf8.row == 2 && utf8.column == 3 &&
           tunix_terminal_cell_scalar(utf8.cells[159]) == ' ' &&
           tunix_terminal_cell_scalar(utf8.cells[160]) == 0xfffd &&
           tunix_terminal_cell_scalar(utf8.cells[161]) == ' ' &&
           tunix_terminal_cell_scalar(utf8.cells[162]) == 'x');
    feed(utf8, "\xe0\x80\x80\xed\xa0\x80\xf4\x90\x80\x80");
    for (unsigned i = 163; i < 173; ++i)
        assert(tunix_terminal_cell_scalar(utf8.cells[i]) == 0xfffd);
    feed(utf8, "\xc3\r\nX");
    assert(utf8.row == 3 && utf8.column == 1 && tunix_terminal_cell_scalar(utf8.cells[240]) == 'X');
    uint32_t random = 7;
    for (unsigned i = 0; i < 100000; ++i) {
        random = random * 1664525 + 1013904223;
        auto c = uint8_t(random >> 24);
        s.feed(&c, 1);
        assert(s.row < 25 && s.column < 80 && s.parameter < 8 && s.top < s.bottom && s.bottom < 25);
    }
}
