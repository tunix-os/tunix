// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "userspace/services/terminal/raster.hpp"
#include <algorithm>
#include <cassert>
#include <fstream>
#include <iterator>
#include <vector>

int main(int argc, char** argv) {
    assert(argc == 2);
    std::ifstream stream(argv[1], std::ios::binary);
    std::vector<uint8_t> data{std::istreambuf_iterator<char>(stream), {}};
    terminal_service::FontStrike font;
    assert(!data.empty() && !font.load(data.data(), data.size() - 1));
    assert(font.load(data.data(), data.size()));
    const unsigned pitch = font.width + 3;
    std::vector<uint32_t> pixels(pitch * font.height, 0xdeadbeef);
    terminal_service::ColorRamps ramps;
    auto paint = [&](unsigned scalar, unsigned cursor) {
        terminal_service::paint_cell(font, ramps, pixels.data(), pitch,
                                     tunix_make_terminal_cell(scalar, 15), cursor);
        for (unsigned y = 0; y < font.height; ++y)
            for (unsigned x = font.width; x < pitch; ++x)
                assert(pixels[y * pitch + x] == 0xdeadbeef);
    };
    paint('A', TU_CURSOR_NONE);
    assert(std::any_of(pixels.begin(), pixels.end(),
                       [](uint32_t p) { return p && p < 0xffffff && (p >> 16) == (p & 255); }));
    paint(' ', TU_CURSOR_BLOCK);
    assert(pixels[0] == 0xffffff);
    paint(' ', TU_CURSOR_UNDERLINE);
    assert(!pixels[0] && pixels[(font.height - 1) * pitch] == 0xffffff);
    paint(' ', TU_CURSOR_BAR);
    assert(pixels[0] == 0xffffff && !pixels[1]);
    assert(font.mask(0x10000) == font.mask('?'));
}
