// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once

#include "microui.h"
#include "atlas.inl"

static int toolkit_width(mu_Font font, const char* text, int length) {
    (void)font;
    int width = 0;
    while (*text && length--) {
        const unsigned glyph = (unsigned char)*text++;
        width += atlas[ATLAS_FONT + (glyph < 128 ? glyph : '?')].w;
    }
    return width;
}

static int toolkit_height(mu_Font font) {
    (void)font;
    return 18;
}

static void toolkit_box(mu_Rect target, mu_Rect clip, int height, mu_Color color) {
    const int left = mu_max(target.x, clip.x);
    const int top = mu_max(target.y, clip.y);
    const int right = mu_min(target.x + target.w, clip.x + clip.w);
    const int bottom = mu_min(target.y + target.h, clip.y + clip.h);
    if (left >= right || top >= bottom)
        return;
    glScissor(left, height - bottom, right - left, bottom - top);
    glClearColor(color.r / 255.0f, color.g / 255.0f, color.b / 255.0f, 1);
    glClear(GL_COLOR_BUFFER_BIT);
}

static void toolkit_glyph(int x, int y, mu_Rect glyph, mu_Rect clip, int height, mu_Color color) {
    /* Turn each row of the tiny demonstration atlas into horizontal spans.
     * This fixture uses GL scissored clears for exact integer coordinates. */
    for (int row = 0; row < glyph.h; ++row) {
        const unsigned char* alpha = atlas_texture + (glyph.y + row) * ATLAS_WIDTH + glyph.x;
        for (int xx = 0; xx < glyph.w;) {
            int start = xx++;
            if (!alpha[start])
                continue;
            while (xx < glyph.w && alpha[xx])
                ++xx;
            toolkit_box(mu_rect(x + start, y + row, xx - start, 1), clip, height, color);
        }
    }
}

static void toolkit_frame(int width, int height) {
    mu_Context* ui = malloc(sizeof(*ui));
    CHECK(ui);
    mu_init(ui);
    ui->text_width = toolkit_width;
    ui->text_height = toolkit_height;
    mu_begin(ui);
    CHECK(mu_begin_window_ex(ui, "Tunix toolkit", mu_rect(8, 8, width - 16, height - 16),
                             MU_OPT_NOCLOSE | MU_OPT_NORESIZE));
    mu_layout_row(ui, 1, (int[]){-1}, 24);
    mu_label(ui, "Wayland EGL");
    mu_button(ui, "Sample action");
    mu_end_window(ui);
    mu_end(ui);

    glViewport(0, 0, width, height);
    glClearColor(0.15f, 0.17f, 0.2f, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    glEnable(GL_SCISSOR_TEST);
    const mu_Rect canvas = mu_rect(0, 0, width, height);
    mu_Rect clip = canvas;
    mu_Command* cmd = NULL;
    unsigned glyphs = 0;
    while (mu_next_command(ui, &cmd)) {
        if (cmd->type == MU_COMMAND_CLIP) {
            clip.x = mu_max(cmd->clip.rect.x, canvas.x);
            clip.y = mu_max(cmd->clip.rect.y, canvas.y);
            clip.w = mu_min(cmd->clip.rect.x + cmd->clip.rect.w, canvas.w) - clip.x;
            clip.h = mu_min(cmd->clip.rect.y + cmd->clip.rect.h, canvas.h) - clip.y;
        } else if (cmd->type == MU_COMMAND_RECT) {
            toolkit_box(cmd->rect.rect, clip, height, cmd->rect.color);
        } else if (cmd->type == MU_COMMAND_TEXT) {
            int x = cmd->text.pos.x;
            for (const unsigned char* letter = (const unsigned char*)cmd->text.str; *letter;
                 ++letter) {
                const mu_Rect glyph = atlas[ATLAS_FONT + (*letter < 128 ? *letter : '?')];
                toolkit_glyph(x, cmd->text.pos.y, glyph, clip, height, cmd->text.color);
                x += glyph.w;
                ++glyphs;
            }
        }
    }
    glDisable(GL_SCISSOR_TEST);
    free(ui);
    CHECK(glyphs > 20 && glGetError() == GL_NO_ERROR);
}
