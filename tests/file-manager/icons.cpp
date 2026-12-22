// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <gtk/gtk.h>
#include <initializer_list>

int main(int argc, char** argv) {
    gtk_init(&argc, &argv);
    auto* settings = gtk_settings_get_default();
    // Dispatch registry discovery and the initial compositor style event.
    gdk_display_sync(gdk_display_get_default());
    gdk_display_sync(gdk_display_get_default());
    auto* theme = gtk_icon_theme_get_default();
    char* name = nullptr;
    g_object_get(settings, "gtk-icon-theme-name", &name, nullptr);
    g_print("GTK theme %s\n", name);
    if (g_strcmp0(name, "Papirus-Dark"))
        return 1;
    g_free(name);
    for (const char* id : {"edit-copy", "folder"}) {
        auto* info = gtk_icon_theme_lookup_icon(theme, id, 37, GTK_ICON_LOOKUP_FORCE_SIZE);
        if (!info)
            return 2;
        auto* path = gtk_icon_info_get_filename(info);
        g_print("GTK icon %s\n", path);
        if (!path || !g_str_has_prefix(path, "/usr/share/icons/Papirus") ||
            !g_str_has_suffix(path, ".svg"))
            return 3;
        GError* error = nullptr;
        auto* pixbuf = gtk_icon_info_load_icon(info, &error);
        if (!pixbuf || gdk_pixbuf_get_width(pixbuf) != 37) {
            g_printerr("%s\n", error ? error->message : "wrong icon dimensions");
            return 4;
        }
        bool visible = false;
        for (int y = 0; y < gdk_pixbuf_get_height(pixbuf); ++y)
            for (int x = 0; x < 37; ++x)
                visible |= gdk_pixbuf_get_pixels(
                               pixbuf)[y * gdk_pixbuf_get_rowstride(pixbuf) + 4 * x + 3] > 0;
        if (!visible)
            return 5;
        g_object_unref(pixbuf);
        g_object_unref(info);
    }
    g_print("GTK PASS shared SVG icons\n");
}
