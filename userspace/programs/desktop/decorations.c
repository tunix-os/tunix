// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "desktop.h"

// Compositor-owned chrome. The buffer is immutable after scene publication.
struct TitleImage {
    struct wlr_buffer base;
    uint32_t pixels[];
};

static void title_destroy(struct wlr_buffer* buffer) {
    struct TitleImage* image = wl_container_of(buffer, image, base);
    wlr_buffer_finish(buffer);
    free(image);
}

static bool title_pixels(struct wlr_buffer* buffer, uint32_t flags, void** data, uint32_t* format,
                         size_t* stride) {
    if (flags & WLR_BUFFER_DATA_PTR_ACCESS_WRITE)
        return false;
    struct TitleImage* image = wl_container_of(buffer, image, base);
    *data = image->pixels;
    *format = DRM_FORMAT_ARGB8888;
    *stride = (size_t)buffer->width * sizeof(uint32_t);
    return true;
}

static void title_unlock(struct wlr_buffer* buffer) {
    (void)buffer;
}

static const struct wlr_buffer_impl title_impl = {
    .destroy = title_destroy,
    .begin_data_ptr_access = title_pixels,
    .end_data_ptr_access = title_unlock,
};

// GTK 3 negotiates via KDE's surface protocol. The request can precede
// the xdg role or arrive after the first configure. Resolve it once, then
// sample its mode at surface commits without scanning other windows.
static void legacy_destroy(struct wl_listener* listener, void* data) {
    (void)data;
    struct View* view = wl_container_of(listener, view, legacy_destroy);
    wl_list_remove(&listener->link);
    view->legacy_frame = NULL;
}

static void attach_frame(struct View* view, struct wlr_server_decoration* frame) {
    if (view->legacy_frame)
        return;
    view->legacy_frame = frame;
    subscribe(&frame->events.destroy, &view->legacy_destroy, legacy_destroy);
}

void new_legacy_frame(struct wl_listener* listener, void* data) {
    (void)listener;
    struct wlr_server_decoration* frame = data;
    struct wlr_xdg_surface* xdg = wlr_xdg_surface_try_from_wlr_surface(frame->surface);
    if (xdg && xdg->role == WLR_XDG_SURFACE_ROLE_TOPLEVEL && xdg->data) {
        struct wlr_scene_tree* content = xdg->data;
        if (content->node.data)
            attach_frame(content->node.data, frame);
    }
}

void find_legacy_frame(struct View* view) {
    if (view->legacy_frame || view->decoration)
        return;
    struct wlr_server_decoration* frame;
    wl_list_for_each(frame, &view->desktop->legacy_frames->decorations, link) {
        if (frame->surface == view->surface) {
            attach_frame(view, frame);
            break;
        }
    }
}

bool framed(const struct View* view) {
    if (is_fullscreen(view) || view->background)
        return false;
    if (view->x11)
        return view->x11->decorations == WLR_XWAYLAND_SURFACE_DECORATIONS_ALL &&
               !wlr_xwayland_surface_has_window_type(view->x11,
                                                     WLR_XWAYLAND_NET_WM_WINDOW_TYPE_SPLASH);
    if (view->decoration)
        return view->decoration->current.mode == WLR_XDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE;
    return view->legacy_frame &&
           view->legacy_frame->mode == WLR_SERVER_DECORATION_MANAGER_MODE_SERVER;
}

int button_left(const struct DecorationTheme* theme, int width, int index) {
    return width - theme->border - (BUTTON_COUNT - index) * theme->title_height;
}

static uint32_t title_ink(uint32_t rgb, uint32_t alpha) {
    const uint32_t red = ((rgb >> 16) * alpha + 127) / 255;
    const uint32_t green = (((rgb >> 8) & 255) * alpha + 127) / 255;
    const uint32_t blue = ((rgb & 255) * alpha + 127) / 255;
    return alpha << 24 | red << 16 | green << 8 | blue;
}

static bool draw_text(struct TitleImage* image, FT_Face face, const char* text, uint32_t ink,
                      int pen, int start, int end, int text_end, int height) {
    const int span = end - start;
    bool complete = true;
    if (face && text) {
        const int baseline =
            (height - (face->size->metrics.height >> 6)) / 2 + (face->size->metrics.ascender >> 6);
        mbstate_t state = {0};
        while (*text && pen < text_end) {
            wchar_t code;
            size_t length = mbrtowc(&code, text, MB_CUR_MAX, &state);
            if (length == (size_t)-1 || length == (size_t)-2) {
                state = (mbstate_t){0};
                complete = false;
                code = '?';
                length = 1;
            }
            text += length;
            if (FT_Load_Char(face, code, FT_LOAD_RENDER)) {
                complete = false;
                continue;
            }
            FT_GlyphSlot glyph = face->glyph;
            if (glyph->bitmap.pixel_mode != FT_PIXEL_MODE_GRAY || glyph->bitmap.pitch < 0) {
                complete = false;
                continue;
            }
            const int left = pen + glyph->bitmap_left;
            const int top = baseline - glyph->bitmap_top;
            if (!glyph->glyph_index || left < start || top < 0 ||
                (int64_t)left + glyph->bitmap.width > text_end ||
                (int64_t)top + glyph->bitmap.rows > height)
                complete = false;
            for (unsigned y = 0; y < glyph->bitmap.rows; ++y) {
                const int py = top + (int)y;
                if (py < 0 || py >= height)
                    continue;
                for (unsigned x = 0; x < glyph->bitmap.width; ++x) {
                    const int px = left + (int)x;
                    if (px >= start && px < end && px < text_end) {
                        const uint32_t gray = glyph->bitmap.buffer[y * glyph->bitmap.pitch + x];
                        image->pixels[(size_t)py * span + (px - start)] = title_ink(ink, gray);
                    }
                }
            }
            pen += glyph->advance.x >> 6;
        }
    }
    return complete && text && !*text;
}

// Rasterize at the output density and give the scene a logical destination.
// Round shared edges, not the sizes of adjacent elements independently.
static int physical(int logical, float scale) {
    double pixels = logical * (double)scale;
    return pixels >= INT_MAX   ? INT_MAX
           : pixels <= INT_MIN ? INT_MIN
                               : (int)(pixels + (pixels < 0 ? -.5 : .5));
}

static struct TitleImage* image_for(int width, int height) {
    if (width < 1 || width > INT_MAX / 4 || height < 1 ||
        (size_t)width > (SIZE_MAX - sizeof(struct TitleImage)) / sizeof(uint32_t) / height)
        return NULL;
    return calloc(1, sizeof(struct TitleImage) + (size_t)width * height * sizeof(uint32_t));
}

// FreeType state belongs to the display loop. Reuse its current size for
// successive labels. Callers needing logical advances use the base metrics.
static FT_Face label_face(struct Desktop* desktop, float scale) {
    FT_Face face = desktop->title_font;
    int size = physical(desktop->decor_theme.title_height * 2 / 3, scale);
    if (!face || (face->size->metrics.y_ppem != size && FT_Set_Pixel_Sizes(face, 0, size)))
        return NULL;
    return face;
}

bool label_buffer(struct Output* output, struct wlr_scene_buffer* node, const char* text,
                  uint32_t color, int width, int height, enum LabelFit fit) {
    float scale = output->wlr ? output->wlr->scale : 1;
    FT_Face face = label_face(output->desktop, scale);
    int w = physical(width, scale), h = physical(height, scale);
    struct TitleImage* image = face ? image_for(w, h) : NULL;
    if (!image)
        return false;
    if (!draw_text(image, face, text, color, 0, 0, w, w, h) && fit == REQUIRE_FULL_LABEL) {
        free(image);
        return false;
    }
    wlr_buffer_init(&image->base, &title_impl, w, h);
    wlr_scene_buffer_set_dest_size(node, width, height);
    wlr_scene_buffer_set_buffer(node, &image->base);
    wlr_buffer_drop(&image->base);
    return true;
}

static void paint_title(struct View* view, int width, int height) {
    const int output_width = view_output(view)->bounds.width;
    int start = 0, end = width;
    // A client can declare geometry wider than the output. Render at most
    // the visible title strip in that case, regardless of the client size.
    if (width > output_width) {
        const int64_t first = -(int64_t)view->box.x;
        const int64_t last = first + output_width;
        start = first <= 0 ? 0 : first < width ? first : width;
        end = last <= 0 ? 0 : last < width ? last : width;
    }
    const int span = end - start;
    struct Output* output = view_output(view);
    const float scale = output->wlr ? output->wlr->scale : 1;
    if (view->title_width == width && view->title_start == start && view->title_span == span &&
        view->title_scale == scale)
        return;
    if (span < 1) {
        wlr_scene_buffer_set_buffer(view->title_image, NULL);
        view->title_width = 0;
        return;
    }
    const int logical_start = start, logical_span = span, logical_height = height;
    start = physical(start, scale);
    end = physical(end, scale);
    height = physical(height, scale);
    const int stride = end - start;
    struct TitleImage* image = image_for(stride, height);
    if (!image)
        return;
    const struct DecorationTheme* theme = &view->desktop->decor_theme;
    const int text_end = physical(button_left(theme, width, 0) - 5, scale);
    const bool vector = theme->style == APPEARANCE_VECTOR;
    const int margin = physical(4, scale);
    if (vector) {
        const uint32_t accent = 0xff000000 | view->desktop->appearance.accent;
        for (int y = margin; y < height - margin; ++y) {
            const int leading = physical(theme->border + 3, scale) + y / 3;
            const int trailing = text_end - y / 3;
            if (leading >= start && leading < end)
                image->pixels[(size_t)y * stride + leading - start] = accent;
            if (trailing >= start && trailing < end)
                image->pixels[(size_t)y * stride + trailing - start] = accent;
        }
    }
    draw_text(image, label_face(view->desktop, scale), view_title(view), theme->ink,
              physical(theme->border + (vector ? 15 : 7), scale), start, end, text_end, height);

    for (int i = 0; i < BUTTON_COUNT; ++i) {
        int logical = button_left(theme, width, i);
        if (logical >= logical_start + logical_span || logical + logical_height <= logical_start)
            continue;
        const int center = physical(logical + logical_height / 2, scale);
        const int inset = physical(3, scale);
        // Inset the visible keycap without shrinking its logical hit target.
        if (theme->style != APPEARANCE_CLASSIC) {
            const int left = physical(logical + 2, scale);
            const int right = physical(logical + logical_height - 2, scale) - 1;
            const uint32_t edge = title_ink(theme->ink, 52);
            const uint32_t face = title_ink(theme->ink, 11);
            for (int y = inset; y < height - inset; ++y) {
                for (int x = left < start ? start : left; x <= right && x < end; ++x) {
                    const bool rim =
                        x == left || x == right || y == inset || y == height - inset - 1;
                    image->pixels[(size_t)y * stride + x - start] = rim ? edge : face;
                }
            }
        }
        int stroke = physical(1, scale);
        for (int y = -margin; y <= margin; ++y)
            for (int x = -margin; x <= margin; ++x) {
                const bool ink = theme->buttons[i] == CLOSE ? abs(abs(x) - abs(y)) < stroke
                                 : theme->buttons[i] == MAXIMIZE
                                     ? (abs(x) > margin - stroke || abs(y) > margin - stroke)
                                     : y >= inset && y < inset + stroke;
                const int px = center + x, py = height / 2 + y;
                if (ink && px >= start && px < end && py >= 0 && py < height)
                    image->pixels[(size_t)py * stride + px - start] = 0xff000000 | theme->ink;
            }
    }

    wlr_buffer_init(&image->base, &title_impl, stride, height);
    wlr_scene_node_set_position(&view->title_image->node, logical_start, theme->border);
    wlr_scene_buffer_set_dest_size(view->title_image, logical_span, logical_height);
    wlr_scene_buffer_set_buffer(view->title_image, &image->base);
    wlr_buffer_drop(&image->base);
    view->title_scale = scale;
    view->title_width = width;
    view->title_start = logical_start;
    view->title_span = span;
}

// Only the frame and client surface may receive a click. Sampling a
// stretched edge of another window's shadow must leave hit-testing intact.
static bool transparent_corner(struct wlr_scene_buffer* buffer, double* x, double* y) {
    (void)buffer;
    (void)x;
    (void)y;
    return false;
}

// One immutable alpha texture, divided into four corners and four edges.
// Changing a window's size moves the corners and stretches the unit strips.
// The untouched center costs no memory or blend work.
enum { radius = 14 };

static bool create_shadow(struct View* view) {
    const int span = radius * 2 + 1;
    struct TitleImage* image = calloc(1, sizeof(*image) + span * span * sizeof(uint32_t));
    if (!image)
        return false;
    for (int y = -radius; y <= radius; y++) {
        for (int x = -radius; x <= radius; x++) {
            float weight = 1.f - (x * x + y * y) / (float)(radius * radius);
            if (weight > 0)
                image->pixels[(y + radius) * span + x + radius] = (uint32_t)(110 * weight * weight)
                                                                  << 24;
        }
    }
    wlr_buffer_init(&image->base, &title_impl, span, span);
    view->shadow = wlr_scene_tree_create(view->chrome);
    if (view->shadow) {
        wlr_scene_node_lower_to_bottom(&view->shadow->node);
        for (int i = 0; i < 8; i++) {
            int slot = i + (i >= 4), x = slot % 3, y = slot / 3;
            struct wlr_scene_buffer* edge = wlr_scene_buffer_create(view->shadow, &image->base);
            if (!edge) {
                wlr_scene_node_destroy(&view->shadow->node);
                view->shadow = NULL;
                break;
            }
            view->shade[i] = edge;
            edge->point_accepts_input = transparent_corner;
            struct wlr_fbox src = {x ? radius + x - 1 : 0, y ? radius + y - 1 : 0,
                                   x == 1 ? 1 : radius, y == 1 ? 1 : radius};
            wlr_scene_buffer_set_source_box(edge, &src);
        }
    }
    wlr_buffer_drop(&image->base);
    return view->shadow != NULL;
}

static void paint_shadow(struct View* view, int width, int height, bool focused) {
    bool enabled = view->desktop->appearance.shadows && !view->maximized && !view->tiled &&
                   !view->zone.width && width > 0 && height > 0;
    if (enabled && !view->shadow && !create_shadow(view))
        return;
    if (!view->shadow)
        return;
    wlr_scene_node_set_enabled(&view->shadow->node, enabled);
    if (!enabled)
        return;
    int left[] = {-radius, 0, width}, top[] = {-radius, 0, height};
    for (int i = 0; i < 8; i++) {
        int slot = i + (i >= 4), x = slot % 3, y = slot / 3;
        struct wlr_scene_buffer* edge = view->shade[i];
        wlr_scene_buffer_set_opacity(edge, focused ? 1.f : .63f);
        wlr_scene_buffer_set_dest_size(edge, x == 1 ? width : radius, y == 1 ? height : radius);
        wlr_scene_node_set_position(&edge->node, left[x], top[y]);
    }
}

void paint_frame(struct View* view) {
    if (!framed(view)) {
        if (view->chrome)
            wlr_scene_node_set_enabled(&view->chrome->node, false);
        return;
    }

    const struct DecorationTheme* theme = &view->desktop->decor_theme;
    if (!view->chrome) {
        view->chrome = wlr_scene_tree_create(view->tree);
        if (!view->chrome)
            return;
        view->back = wlr_scene_rect_create(view->chrome, 1, 1, theme->muted_accent);
        view->title_fill = wlr_scene_rect_create(view->chrome, 1, 1, theme->inactive);
        view->title_image = wlr_scene_buffer_create(view->chrome, NULL);
        if (!view->back || !view->title_fill || !view->title_image) {
            wlr_scene_node_destroy(&view->chrome->node);
            view->chrome = NULL;
            view->back = NULL;
            view->title_fill = NULL;
            view->title_image = NULL;
            return;
        }
        wlr_scene_node_lower_to_bottom(&view->chrome->node);
    }

    const struct wlr_box geometry = view_geometry(view);
    const int width = geometry.width > 0 && geometry.width < INT_MAX - 2 * theme->border
                          ? geometry.width + 2 * theme->border
                          : view->box.width;
    const int height =
        geometry.height > 0 && geometry.height < INT_MAX - 2 * theme->border - theme->title_height
            ? geometry.height + 2 * theme->border + theme->title_height
            : view->box.height;
    wlr_scene_rect_set_size(view->back, width, height);
    const bool focused = view->desktop->input.focus == view;
    paint_shadow(view, width, height, focused);
    wlr_scene_rect_set_color(view->back, focused ? theme->accent : theme->muted_accent);
    wlr_scene_rect_set_color(view->title_fill, focused ? theme->active : theme->inactive);
    const int inner = width - 2 * theme->border;
    wlr_scene_rect_set_size(view->title_fill, inner > 0 ? inner : 0, theme->title_height);
    wlr_scene_node_set_position(&view->title_fill->node, theme->border, theme->border);
    paint_title(view, width, theme->title_height);
    wlr_scene_node_set_enabled(&view->chrome->node, true);
}

void select_decoration(struct View* view) {
    const bool client = view->background || view->decoration->requested_mode ==
                                                WLR_XDG_TOPLEVEL_DECORATION_V1_MODE_CLIENT_SIDE;
    wlr_xdg_toplevel_decoration_v1_set_mode(
        view->decoration, client ? WLR_XDG_TOPLEVEL_DECORATION_V1_MODE_CLIENT_SIDE
                                 : WLR_XDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
}

static void decoration_mode(struct wl_listener* listener, void* data) {
    (void)data;
    struct View* view = wl_container_of(listener, view, decoration_mode);
    if (view_ready(view)) {
        select_decoration(view);
        if (!view->background)
            layout_view(view, true);
    }
}

static void decoration_destroy(struct wl_listener* listener, void* data) {
    (void)data;
    struct View* view = wl_container_of(listener, view, decoration_destroy);
    wl_list_remove(&view->decoration_mode.link);
    wl_list_remove(&view->decoration_destroy.link);
    view->decoration = NULL;
    if (!view->background)
        layout_view(view, false);
}

void new_decoration(struct wl_listener* listener, void* data) {
    (void)listener;
    struct wlr_xdg_toplevel_decoration_v1* decoration = data;
    struct wlr_scene_tree* content = decoration->toplevel->base->data;
    if (!content)
        return;
    struct View* view = content->node.data;
    view->decoration = decoration;
    subscribe(&decoration->events.request_mode, &view->decoration_mode, decoration_mode);
    subscribe(&decoration->events.destroy, &view->decoration_destroy, decoration_destroy);
    if (view_ready(view)) {
        select_decoration(view);
        if (!view->background)
            layout_view(view, true);
    }
}

static void read_decoration_theme(struct DecorationTheme* theme, const char* path) {
    FILE* file = fopen(path, "r");
    if (!file)
        return;
    char* line = NULL;
    size_t capacity = 0;
    while (getline(&line, &capacity, file) >= 0) {
        line[strcspn(line, "\r\n")] = 0;
        char* value = strchr(line, '=');
        if (!value)
            continue;
        *value++ = 0;
        char* end;
        long number = strtol(value, &end, 10);
        if (!strcmp(line, "border") && !*end && number >= 1 && number <= 16)
            theme->border = number;
        else if (!strcmp(line, "title_height") && !*end && number >= 16 && number <= 96)
            theme->title_height = number;
        else if (!strcmp(line, "font") && *value == '/' && strlen(value) < sizeof(theme->font))
            strcpy(theme->font, value);
        else if (!strcmp(line, "buttons") && strlen(value) == BUTTON_COUNT && strchr(value, '-') &&
                 strchr(value, '+') && strchr(value, 'x')) {
            for (int i = 0; i < BUTTON_COUNT; ++i)
                theme->buttons[i] = value[i] == '-' ? MINIMIZE : value[i] == '+' ? MAXIMIZE : CLOSE;
        } else if (value[0] == '#' && strlen(value) == 7) {
            float* color = !strcmp(line, "active")     ? theme->active
                           : !strcmp(line, "inactive") ? theme->inactive
                                                       : NULL;
            unsigned long rgb = strtoul(value + 1, &end, 16);
            if (color && !*end && rgb <= 0xffffff)
                for (int i = 0; i < 3; ++i)
                    color[i] = ((rgb >> (16 - 8 * i)) & 255) / 255.f;
        }
    }
    free(line);
    fclose(file);
}

void load_decoration_theme(struct Desktop* desktop) {
    desktop->decor_theme = (struct DecorationTheme){
        .border = 3,
        .title_height = 26,
        .active = {0.19f, 0.28f, 0.38f, 1},
        .inactive = {0.12f, 0.15f, 0.19f, 1},
        .ink = 0xffffff,
        .buttons = {MINIMIZE, MAXIMIZE, CLOSE},
        .font = "/usr/share/fonts/truetype/firacode/FiraCode-Regular.ttf",
    };
    read_decoration_theme(&desktop->decor_theme, "/etc/tunix-desktop.conf");
    const char* home = getenv("HOME");
    char path[PATH_MAX];
    if (home) {
        const int length = snprintf(path, sizeof(path), "%s/.config/tunix-desktop/theme", home);
        if (length >= 0 && (size_t)length < sizeof(path))
            read_decoration_theme(&desktop->decor_theme, path);
    }

    static const struct {
        uint32_t active, inactive, ink;
    } presets[] = {
        [APPEARANCE_MIDNIGHT] = {0x373063, 0x292740, 0xf5edff},
        [APPEARANCE_LIGHT] = {0xdce9fb, 0xe8edf4, 0x202c3a},
        [APPEARANCE_FOREST] = {0x215a46, 0x263e35, 0xe8fff0},
    };
    const enum appearance_theme preset = desktop->appearance.frame;
    if (preset != APPEARANCE_DEFAULT) {
        desktop->decor_theme.ink = presets[preset].ink;
        for (unsigned channel = 0; channel < 3; ++channel) {
            const unsigned shift = (2 - channel) * 8;
            desktop->decor_theme.active[channel] =
                ((presets[preset].active >> shift) & 255) / 255.f;
            desktop->decor_theme.inactive[channel] =
                ((presets[preset].inactive >> shift) & 255) / 255.f;
        }
    }
    struct DecorationTheme* theme = &desktop->decor_theme;
    theme->style = desktop->appearance.style;
    if (theme->style == APPEARANCE_TRACE) {
        theme->border = 1;
        theme->title_height = 23;
    } else if (theme->style == APPEARANCE_VECTOR) {
        theme->border = 2;
        theme->title_height = 24;
    }
    if (theme->style != APPEARANCE_CLASSIC && preset == APPEARANCE_DEFAULT) {
        const float trace[] = {0.063f, 0.098f, 0.133f, 1};
        const float vector[] = {0.137f, 0.161f, 0.255f, 1};
        const float inactive[] = {0.086f, 0.106f, 0.129f, 1};
        memcpy(theme->active, theme->style == APPEARANCE_VECTOR ? vector : trace,
               sizeof(theme->active));
        memcpy(theme->inactive, inactive, sizeof(theme->inactive));
    }
    for (unsigned i = 0; i < 3; ++i) {
        theme->accent[i] = ((desktop->appearance.accent >> (16 - 8 * i)) & 255) / 255.f;
        theme->muted_accent[i] = theme->accent[i] * 0.46f;
    }
    theme->accent[3] = theme->muted_accent[3] = 1;
    if (desktop->title_font) {
        FT_Done_Face(desktop->title_font);
        desktop->title_font = NULL;
    }
    if (!desktop->fonts && FT_Init_FreeType(&desktop->fonts))
        return;
    if (!FT_New_Face(desktop->fonts, desktop->decor_theme.font, 0, &desktop->title_font) &&
        label_face(desktop, 1))
        desktop->title_advance = (desktop->title_font->size->metrics.max_advance >> 6) + 1;
}
