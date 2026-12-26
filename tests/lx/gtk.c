// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "frame.h"
#include <gtk/gtk.h>

static int changed, check, result;

static gboolean draw(GtkWidget* area, cairo_t* cr, gpointer data) {
    (void)data;
    cairo_set_source_rgb(cr, 30.0 / 255, changed ? 122.0 / 255 : 55.0 / 255, 90.0 / 255);
    cairo_paint(cr);
    PangoLayout* text =
        gtk_widget_create_pango_layout(area, changed ? "GTK 3 on Tunix" : "Linux / Wayland");
    PangoFontDescription* font = pango_font_description_from_string("DejaVu Sans 14");
    pango_layout_set_font_description(text, font);
    cairo_set_source_rgb(cr, 1, 1, 1);
    cairo_move_to(cr, 24, 38);
    pango_cairo_show_layout(cr, text);
    pango_font_description_free(font);
    g_object_unref(text);
    return TRUE;
}

static gboolean next_frame(void* area) {
    if (!changed && (!check || frame_visible(0x1e375a))) {
        changed = 1;
        gtk_widget_queue_draw(area);
        return check;
    }
    if (check && changed && frame_visible(0x1e7a5a)) {
        puts("Linux GTK: Wayland title and repaint passed");
        gtk_main_quit();
        return FALSE;
    }
    return TRUE;
}

static gboolean timeout(void* unused) {
    (void)unused;
    result = 1;
    gtk_main_quit();
    return FALSE;
}

int main(int argc, char** argv) {
    check = argc > 1 && !strcmp(argv[1], "--check");
    gtk_init(&argc, &argv);
    GtkWidget* window = gtk_window_new(GTK_WINDOW_TOPLEVEL);
    GtkWidget* area = gtk_drawing_area_new();
    gtk_window_set_default_size(GTK_WINDOW(window), 260, 120);
    gtk_container_add(GTK_CONTAINER(window), area);
    g_signal_connect(area, "draw", G_CALLBACK(draw), NULL);
    g_signal_connect(window, "destroy", G_CALLBACK(gtk_main_quit), NULL);
    gtk_widget_show_all(window);
    g_timeout_add(40, next_frame, area);
    if (check)
        g_timeout_add(5000, timeout, NULL);
    gtk_main();
    return result;
}
