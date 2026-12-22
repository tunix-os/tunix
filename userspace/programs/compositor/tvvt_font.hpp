// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <ft2build.h>
#include FT_CACHE_H
#include FT_GLYPH_H
#include FT_LCD_FILTER_H
#include "tvvt_config.h"

inline bool defaults_to_emoji(uint32_t scalar) {
    static constexpr struct {
        uint32_t first, last;
    } ranges[] = {

#include "tvvt_emoji_presentation.inc"
    };
    size_t first = 0, end = sizeof(ranges) / sizeof(*ranges);
    while (first < end) {
        const auto middle = first + (end - first) / 2;
        if (scalar < ranges[middle].first)
            end = middle;
        else if (scalar > ranges[middle].last)
            first = middle + 1;
        else
            return true;
    }
    return false;
}

/** The FreeType cache owns rasterized glyphs. Each draw borrows a cache node
 * for the duration of the blend, so an eviction cannot invalidate its bitmap. */
class TerminalFont {
    FT_Library library_{};
    FTC_Manager manager_{};
    FTC_ImageCache images_{};
    FTC_CMapCache maps_{};
    char* paths_[2]{};
    char* emoji_{};
    FTC_ScalerRec emoji_scale_{};
    unsigned size_{};

    static FT_Error face(FTC_FaceID id, FT_Library library, FT_Pointer, FT_Face* out) {
        return FT_New_Face(library, static_cast<const char*>(id), 0, out);
    }

    void reset() {
        if (manager_)
            FTC_Manager_Done(manager_);
        if (library_)
            FT_Done_FreeType(library_);
        manager_ = nullptr;
        library_ = nullptr;
        emoji_scale_ = {};
        free(paths_[0]);
        free(paths_[1]);
        free(emoji_);
        paths_[0] = paths_[1] = emoji_ = nullptr;
    }

    template <typename T> static void exchange(T& a, T& b) {
        auto old = a;
        a = b;
        b = old;
    }

public:
    static constexpr const char* primary =
        "/usr/share/fonts/truetype/firacode/FiraCode-Regular.ttf";
    static constexpr const char* fallback = "/usr/share/fonts/opentype/unifont/unifont.otf";
    enum class Presentation { automatic, text, emoji };
    unsigned width{}, height{}, ascent{};

    TerminalFont() = default;
    TerminalFont(const TerminalFont&) = delete;
    TerminalFont& operator=(const TerminalFont&) = delete;

    ~TerminalFont() {
        reset();
    }

    void swap(TerminalFont& other) {
        exchange(library_, other.library_);
        exchange(manager_, other.manager_);
        exchange(images_, other.images_);
        exchange(maps_, other.maps_);
        exchange(paths_[0], other.paths_[0]);
        exchange(paths_[1], other.paths_[1]);
        exchange(emoji_, other.emoji_);
        exchange(emoji_scale_, other.emoji_scale_);
        exchange(size_, other.size_);
        exchange(width, other.width);
        exchange(height, other.height);
        exchange(ascent, other.ascent);
    }

    bool open(const char* primary_path, const char* fallback_path, const char* emoji_path,
              unsigned size) {
        reset();
        paths_[0] = strdup(primary_path);
        paths_[1] = strdup(fallback_path);
        emoji_ = strdup(emoji_path);
        if (!paths_[0] || !paths_[1] || !emoji_)
            return false;
        size_ = size;
        if (FT_Init_FreeType(&library_) ||
            FTC_Manager_New(library_, 0, 0, 2 * 1024 * 1024, face, nullptr, &manager_) ||
            FTC_ImageCache_New(manager_, &images_) || FTC_CMapCache_New(manager_, &maps_))
            return false;
        // FreeType builds using Harmony can return Unimplemented_Feature here
        // and still provide horizontal LCD masks.
        FT_Library_SetLcdFilter(library_, FT_LCD_FILTER_DEFAULT);
        FTC_ScalerRec scale{paths_[0], 0, size, 1, 0, 0};
        FT_Size strike;
        if (FTC_Manager_LookupSize(manager_, &scale, &strike))
            return false;
        const auto& metrics = strike->metrics;
        width = (metrics.max_advance + 32) >> 6;
        ascent = (metrics.ascender + 63) >> 6;
        height = ascent + ((-metrics.descender + 63) >> 6);
        const auto emoji_id = emoji_;
        FT_Face emoji_face;
        if (*emoji_path && !FTC_Manager_LookupFace(manager_, emoji_id, &emoji_face) &&
            FT_HAS_COLOR(emoji_face) && emoji_face->num_fixed_sizes > 0) {
            // Use the nearest available bitmap strike. The draw fits the
            // glyph to the text grid, whose metrics still come from Fira Code.
            const auto delta = [&](const FT_Bitmap_Size& bitmap) {
                const long difference = bitmap.y_ppem - long(height) * 64;
                return difference < 0 ? -difference : difference;
            };
            const auto* strike = emoji_face->available_sizes;
            for (int i = 1; i < emoji_face->num_fixed_sizes; ++i)
                if (delta(emoji_face->available_sizes[i]) < delta(*strike))
                    strike = &emoji_face->available_sizes[i];
            emoji_scale_ = {emoji_id,
                            FT_UInt((strike->x_ppem + 32) >> 6),
                            FT_UInt((strike->y_ppem + 32) >> 6),
                            1,
                            0,
                            0};
        }
        return width && height;
    }

    bool paint(uint32_t scalar, uint32_t* cell, unsigned pitch, unsigned columns, uint32_t fg,
               uint32_t bg, Presentation presentation = Presentation::automatic, bool bold = false,
               tvvt_antialias antialias = TVVT_AA_GRAY) const {
        if (scalar == ' ')
            return true;
        if (emoji_scale_.face_id &&
            (presentation == Presentation::emoji ||
             (presentation == Presentation::automatic && scalar >= 0x80 &&
              defaults_to_emoji(scalar))) &&
            paint_emoji(scalar, cell, pitch, columns))
            return true;
        const bool subpixel = antialias == TVVT_AA_RGB || antialias == TVVT_AA_BGR;
        const FT_ULong normal = FT_LOAD_RENDER | FT_LOAD_TARGET_NORMAL;
        const FT_ULong mode = antialias == TVVT_AA_MONO
                                  ? FT_LOAD_RENDER | FT_LOAD_TARGET_MONO | FT_LOAD_MONOCHROME
                              : subpixel ? FT_LOAD_RENDER | FT_LOAD_TARGET_LCD
                                         : normal;
        for (const char* path : paths_) {
            if (!path || !*path)
                continue;
            FTC_ScalerRec scale{const_cast<char*>(path), 0, size_, 1, 0, 0};
            const auto id = FTC_CMapCache_Lookup(maps_, scale.face_id, -1, scalar);
            FT_Glyph glyph;
            FTC_Node node;
            if (!id || (FTC_ImageCache_LookupScaler(images_, &scale, mode, id, &glyph, &node) &&
                        (mode == normal ||
                         FTC_ImageCache_LookupScaler(images_, &scale, normal, id, &glyph, &node))))
                continue;
            if (glyph->format != FT_GLYPH_FORMAT_BITMAP) {
                FTC_Node_Unref(node, manager_);
                continue;
            }
            const auto image = reinterpret_cast<FT_BitmapGlyph>(glyph);
            const auto& bitmap = image->bitmap;
            const int top = int(ascent) - image->top;
            const int span = width * columns;
            const bool lcd = bitmap.pixel_mode == FT_PIXEL_MODE_LCD;
            const unsigned glyph_width = lcd ? bitmap.width / 3 : bitmap.width;
            // The fallback's advance can differ from the primary font. Center
            // the bitmap in its allocated columns and clip it to that cell.
            const int left = path == paths_[0] ? image->left : (span - int(glyph_width)) / 2;
            for (unsigned y = 0; y < bitmap.rows; ++y) {
                const int row = top + int(y);
                if (row < 0 || row >= int(height))
                    continue;
                const auto* source = bitmap.buffer + ptrdiff_t(y) * bitmap.pitch;
                auto* dst = cell + size_t(row) * pitch;
                if (lcd) {
                    paint_lcd_row(source, dst, left, span, glyph_width, fg, bg, bold,
                                  antialias == TVVT_AA_BGR);
                    continue;
                }
                unsigned previous = 0;
                // Widen a bold mask by one pixel within its existing cell.
                // Keeping the cached mask immutable avoids storing a second strike.
                for (unsigned x = 0; x < bitmap.width + unsigned(bold); ++x) {
                    const int column = left + int(x);
                    const unsigned alpha = x == bitmap.width ? 0
                                           : bitmap.pixel_mode == FT_PIXEL_MODE_MONO
                                               ? ((source[x / 8] >> (7 - x % 8)) & 1) * 255
                                           : bitmap.pixel_mode == FT_PIXEL_MODE_GRAY ? source[x]
                                                                                     : 0;
                    const unsigned ink = bold && previous > alpha ? previous : alpha;
                    previous = alpha;
                    const unsigned coverage =
                        antialias == TVVT_AA_MONO ? (ink >= 128 ? 255 : 0) : ink;
                    if (coverage && column >= 0 && column < span)
                        dst[column] = blend(fg, bg, coverage);
                }
            }
            FTC_Node_Unref(node, manager_);
            return true;
        }
        return false;
    }

private:
    /** FreeType provides three coverage bytes per LCD pixel. Bold dilation,
     * clipping and LCD order operate on whole pixels. */
    static void paint_lcd_row(const uint8_t* source, uint32_t* dest, int left, int span,
                              unsigned count, uint32_t fg, uint32_t bg, bool bold, bool bgr) {
        unsigned previous[3]{};
        for (unsigned x = 0; x < count + unsigned(bold); ++x) {
            const int column = left + int(x);
            uint32_t rgb = 0;
            for (unsigned channel = 0; channel < 3; ++channel) {
                const unsigned shift = (2 - channel) * 8;
                const unsigned alpha =
                    x < count ? source[x * 3 + (bgr ? 2 - channel : channel)] : 0;
                const unsigned ink = bold && previous[channel] > alpha ? previous[channel] : alpha;
                previous[channel] = alpha;
                rgb |= blend_channel(fg, bg, shift, ink);
            }
            if (column >= 0 && column < span)
                dest[column] = rgb;
        }
    }

    bool paint_emoji(uint32_t scalar, uint32_t* cell, unsigned pitch, unsigned columns) const {
        auto scale = emoji_scale_; // FreeType takes a mutable scaler pointer.
        const auto id = FTC_CMapCache_Lookup(maps_, scale.face_id, -1, scalar);
        FT_Glyph glyph;
        FTC_Node node;
        if (!id || FTC_ImageCache_LookupScaler(images_, &scale, FT_LOAD_RENDER | FT_LOAD_COLOR, id,
                                               &glyph, &node))
            return false;
        bool colored = false;
        if (glyph->format == FT_GLYPH_FORMAT_BITMAP) {
            const auto& bitmap = reinterpret_cast<FT_BitmapGlyph>(glyph)->bitmap;
            colored = bitmap.pixel_mode == FT_PIXEL_MODE_BGRA && bitmap.rows && bitmap.width;
            if (colored)
                blend_emoji(bitmap, cell, pitch, columns);
        }
        FTC_Node_Unref(node, manager_);
        return colored;
    }

    void blend_emoji(const FT_Bitmap& bitmap, uint32_t* cell, unsigned pitch,
                     unsigned columns) const {
        const unsigned span = width * columns;
        unsigned w = span, h = height;
        if (uint64_t(w) * bitmap.rows < uint64_t(h) * bitmap.width)
            h = (uint64_t(w) * bitmap.rows + bitmap.width / 2) / bitmap.width;
        else
            w = (uint64_t(h) * bitmap.width + bitmap.rows / 2) / bitmap.rows;
        if (!w)
            w = 1;
        if (!h)
            h = 1;
        cell += (span - w) / 2 + size_t((height - h) / 2) * pitch;
        for (unsigned y = 0; y < h; ++y) {
            const unsigned first_y = (4ull * y + 1) * bitmap.rows / (4ull * h);
            const unsigned second_y = (4ull * y + 3) * bitmap.rows / (4ull * h);
            const auto* top = bitmap.buffer + ptrdiff_t(first_y) * bitmap.pitch;
            const auto* bottom = bitmap.buffer + ptrdiff_t(second_y) * bitmap.pitch;
            for (unsigned x = 0; x < w; ++x) {
                const unsigned left = (4ull * x + 1) * bitmap.width / (4ull * w);
                const unsigned right = (4ull * x + 3) * bitmap.width / (4ull * w);
                const auto average = [&](unsigned channel) {
                    return (top[4 * left + channel] + top[4 * right + channel] +
                            bottom[4 * left + channel] + bottom[4 * right + channel] + 2) /
                           4;
                };
                // FreeType returns premultiplied BGRA. Use the painted cell
                // below each sample, including the second cell of a wide glyph.
                auto& pixel = cell[size_t(y) * pitch + x];
                const unsigned inverse = 255 - average(3);
                uint32_t rgb = 0;
                for (unsigned channel = 0; channel < 3; ++channel) {
                    const unsigned shift = channel * 8;
                    rgb |= (average(channel) + (((pixel >> shift) & 255) * inverse + 127) / 255)
                           << shift;
                }
                pixel = rgb;
            }
        }
    }

    static uint32_t blend_channel(uint32_t fg, uint32_t bg, unsigned shift, unsigned alpha) {
        return ((((fg >> shift) & 255) * alpha + ((bg >> shift) & 255) * (255 - alpha) + 127) / 255)
               << shift;
    }

    static uint32_t blend(uint32_t fg, uint32_t bg, unsigned alpha) {
        return blend_channel(fg, bg, 16, alpha) | blend_channel(fg, bg, 8, alpha) |
               blend_channel(fg, bg, 0, alpha);
    }
};
