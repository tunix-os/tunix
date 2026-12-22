// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "../userspace/services/terminal/cursor.hpp"
#include "../userspace/programs/compositor/tvvt_compose.hpp"
#include "../userspace/programs/compositor/tvvt_history.hpp"
#include <cassert>
#include <cstring>

struct Screen : terminal_service::Screen {
    tunix_terminal_cell grid[4000]{};
    bool damage[25]{};

    Screen() {
        initialize(80, 25, grid, damage);
    }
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
    assert((tunix_terminal_cell_attribute(s.cells[9 * 80 + 19])) == 10 &&
           (tunix_terminal_cell_scalar(s.cells[9 * 80 + 19])) == 'Z');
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
    assert((tunix_terminal_cell_scalar(window.cells[0])) == 'h' &&
           (tunix_terminal_cell_scalar(window.cells[80])) == 's');
    assert((tunix_terminal_cell_scalar(window.cells[160])) == ' ' &&
           (tunix_terminal_cell_scalar(window.cells[240])) == 'f');
    feed(window, "\033[2;1H\033M");
    assert((tunix_terminal_cell_scalar(window.cells[80])) == ' ' &&
           (tunix_terminal_cell_scalar(window.cells[160])) == 's');
    feed(window, "\033[2;1Habcd\033[2;2H\033[2@XY\033[1P");
    assert((tunix_terminal_cell_scalar(window.cells[80])) == 'a' &&
           (tunix_terminal_cell_scalar(window.cells[81])) == 'X' &&
           (tunix_terminal_cell_scalar(window.cells[82])) == 'Y' &&
           (tunix_terminal_cell_scalar(window.cells[83])) == 'c');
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
    assert(tunix_terminal_cell_scalar(small[0]) == 'p' &&
           tunix_terminal_cell_scalar(small[3]) == 'm');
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
    Screen graphical;
    graphical.wide_cells = true;
    graphical.compose = compose_latin;
    feed(graphical, "\033ce\xcc\x81界x");
    assert(graphical.column == 4 && Screen::scalar(graphical.cells[0]) == 0xe9 &&
           graphical.continued(2) && Screen::scalar(graphical.cells[3]) == 'x');
    feed(graphical, "\033[3G\033[X");
    assert(Screen::scalar(graphical.cells[1]) == ' ' && Screen::scalar(graphical.cells[2]) == ' ');
    feed(graphical, "\033[80G界");
    assert(graphical.row == 1 && graphical.continued(81));
    assert(graphical.cells[79] & Screen::soft_wrap);
    feed(graphical, "\033[?1006;1002h\033[?2004h");
    assert(graphical.mouse_mode == 1002 && graphical.sgr_mouse && graphical.bracketed_paste);
    feed(graphical, "\033[?1006;1002l");
    assert(!graphical.mouse_mode && !graphical.sgr_mouse);
    using TrueColorScreen = terminal_service::GraphicalScreen;
    TrueColorScreen indexed;
    terminal_service::GraphicalCell indexed_grid[32]{};
    bool indexed_damage[2]{};
    indexed.wide_cells = true;
    indexed.initialize(8, 2, indexed_grid, indexed_damage);
    const auto feed_graphical = [&](const char* text) {
        indexed.feed(reinterpret_cast<const uint8_t*>(text), strlen(text));
    };
    const char* indexed_escapes =
        "\033[38;5;208;48;5;17mX\033[7mY\033[0m\033(B\033[>4;2m\033]2;title\007Z";
    feed_graphical(indexed_escapes);
    const auto& a = indexed.cells[0];
    const auto& b = indexed.cells[1];
    assert(a.foreground == 208 && a.background == 17);
    assert(b.foreground == 17 && b.background == 208);
    assert(indexed.scalar(indexed.cells[2]) == 'Z' && indexed.colors(indexed.cells[2]) == 7);
    constexpr unsigned rgb = TrueColorScreen::direct_color;
    feed_graphical("\033[38;2;1;2");
    feed_graphical(";3;48:2::4:5:6mA\033[1;7mB\033[39;49;27;22mC");
    assert(indexed.cells[3].foreground == (rgb | 0x010203) &&
           indexed.cells[3].background == (rgb | 0x040506));
    assert(indexed.cells[4].foreground == (rgb | 0x040506) &&
           indexed.cells[4].background == (rgb | 0x010203));
    assert(indexed.cells[5].foreground == 7 && indexed.cells[5].background == 0);
    assert(indexed.character(indexed.cells[4]) ==
           ('B' | TrueColorScreen::bold_glyph | TrueColorScreen::bold_background));
    assert(indexed.character(indexed.cells[5]) == 'C');
    feed_graphical("\033[48:2:3:4:5:6;38;2;256;0;0mD\033[48;2;12;34;56mE\033[38:2:1:2:3mF");
    assert(indexed.cells[6].foreground == 7 && indexed.cells[6].background == 0);
    assert(indexed.cells[7].background == (rgb | 0x0c2238) && indexed.wrapped(indexed.cells[7]));
    assert(indexed.cells[8].foreground == (rgb | 0x010203));
    feed_graphical("\033[?1049h\033[0m\033[?1049l😁❤\xef\xb8");
    feed_graphical("\x8f");
    assert(indexed.scalar(indexed.cells[9]) == 0x1f601 && indexed.continued(10));
    assert(indexed.cells[9].background == (rgb | 0x0c2238));
    assert(indexed.character(indexed.cells[11]) == (0x2764 | TrueColorScreen::emoji_presentation));
    feed_graphical("❤\xef\xb8\x8e");
    assert(indexed.character(indexed.cells[12]) == (0x2764 | TrueColorScreen::text_presentation));
    TerminalHistory<terminal_service::GraphicalCell> color_history;
    indexed.history_context = &color_history;
    indexed.save_history = [](void* context, const terminal_service::GraphicalCell* cells,
                              unsigned cols, bool wrapped) {
        static_cast<decltype(color_history)*>(context)->push(cells, cols, wrapped);
    };
    feed_graphical("\r\n");
    assert(color_history.last->cells[4].background == (rgb | 0x010203) &&
           color_history.last->wrapped);
    assert(indexed.character(color_history.last->cells[4]) ==
           ('B' | TrueColorScreen::bold_glyph | TrueColorScreen::bold_background));
    color_history.move(1);
    color_history.limit(0);
    assert(!color_history.first && !color_history.last && !color_history.view &&
           !color_history.used);

    indexed.initialize(8, 2, indexed_grid, indexed_damage);
    feed_graphical("\033[1;31mA\033[7mB\033[27;91mC\033[38;2;1;2;3mD\033[22;31mE");
    const auto display_colors = TrueColorScreen::display_colors;
    assert(display_colors(indexed.cells[0], false).foreground == 1);
    assert(display_colors(indexed.cells[0], true).foreground == 9);
    assert(display_colors(indexed.cells[1], false).background == 1);
    assert(display_colors(indexed.cells[1], true).background == 9);
    assert(display_colors(indexed.cells[2], true).foreground == 9);
    assert(display_colors(indexed.cells[3], true).foreground == (rgb | 0x010203));
    assert(display_colors(indexed.cells[4], true).foreground == 1);

    TerminalHistory<tunix_terminal_cell> history;
    const tunix_terminal_cell line[]{
        tunix_make_terminal_cell('A', 7),
        tunix_make_terminal_cell('B', 7),
    };
    const size_t row_bytes = sizeof(decltype(history)::Row) + sizeof(line);
    history.budget = row_bytes * 2;
    history.push(line, 2, true);
    history.move(1);
    const auto* anchor = history.view;
    history.push(line, 2, false);
    assert(history.view == anchor && history.view->wrapped);
    history.push(line, 2, false);
    assert(history.used == history.budget && history.view == history.first &&
           history.first->newer == history.last && !history.view->wrapped);
    history.move(-2);
    assert(!history.view);
    uint32_t random = 7;
    for (unsigned i = 0; i < 100000; ++i) {
        random = random * 1664525 + 1013904223;
        auto c = uint8_t(random >> 24);
        s.feed(&c, 1);
        assert(s.row < 25 && s.column < 80 && s.parameter < 8 && s.top < s.bottom && s.bottom < 25);
    }
}
