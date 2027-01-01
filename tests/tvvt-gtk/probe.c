// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

// Exercise GDK's native Wayland window role and the panel's layer-shell role.
#include <gdk/gdkwayland.h>
#include <gtk/gtk.h>
#include <gtk-layer-shell.h>
#include <locale.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

static gboolean font_changed(gpointer initial) {
    char* name = NULL;
    g_object_get(gtk_settings_get_default(), "gtk-font-name", &name, NULL);
    const gboolean changed = g_strcmp0(name, initial) != 0;
    g_free(name);
    if (changed)
        gtk_main_quit();
    return changed ? G_SOURCE_REMOVE : G_SOURCE_CONTINUE;
}

static gboolean timeout(gpointer unused) {
    (void)unused;
    gtk_main_quit();
    return G_SOURCE_REMOVE;
}

int main(int argc, char** argv) {
    const bool panel = argc == 1;
    const bool follow = argc == 2 && !strcmp(argv[1], "--follow-font");
    const bool font = follow || (argc == 2 && !strcmp(argv[1], "--font"));
    if (!panel && !font && (argc != 2 || strcmp(argv[1], "--window")))
        return 2;
    const char* locale = setlocale(LC_CTYPE, "");
    if (!locale || strcmp(locale, "C.UTF-8")) {
        fputs("TVVT GTK probe requires the C.UTF-8 session locale\n", stderr);
        return 1;
    }
    if (!gtk_init_check(NULL, NULL) || !GDK_IS_WAYLAND_DISPLAY(gdk_display_get_default())) {
        fputs("TVVT GTK probe could not open the Wayland display\n", stderr);
        return 1;
    }

    if (font) {
        GtkSettings* settings = gtk_settings_get_default();
        // Receive registry globals, then the initial compositor style.
        gdk_display_sync(gdk_display_get_default());
        gdk_display_sync(gdk_display_get_default());
        char* name = NULL;
        g_object_get(settings, "gtk-font-name", &name, NULL);
        if (follow) {
            g_timeout_add(100, font_changed, name);
            g_timeout_add_seconds(60, timeout, NULL);
            gtk_main();
            g_free(name);
            g_object_get(settings, "gtk-font-name", &name, NULL);
        }
        GtkWidget* entry = gtk_entry_new();
        g_object_ref_sink(entry);
        GdkRGBA base;
        if (gtk_style_context_lookup_color(gtk_widget_get_style_context(entry), "theme_base_color",
                                           &base))
            g_print("%s GTK base #%02x%02x%02x\n", follow ? "Live" : "New",
                    (int)(255 * base.red + .5), (int)(255 * base.green + .5),
                    (int)(255 * base.blue + .5));
        g_object_unref(entry);
        g_print("%s GTK font %s\n", follow ? "Live" : "New", name);
        g_free(name);
        return 0;
    }

    GtkWidget* window = gtk_window_new(GTK_WINDOW_TOPLEVEL);
    g_signal_connect(window, "destroy", G_CALLBACK(gtk_main_quit), NULL);
    gtk_window_set_title(GTK_WINDOW(window), "Tunix GTK probe");
    GtkWidget* label = gtk_label_new(panel ? "Tunix panel" : "Tunix GTK • UTF-8");
    gtk_container_add(GTK_CONTAINER(window), label);
    GtkCssProvider* style = gtk_css_provider_new();
    const char* css = panel ? "window { background: #38a07a; color: #fff; }"
                            : "window { background: #416da2; color: #fff; }";
    if (!gtk_css_provider_load_from_data(style, css, -1, NULL))
        return 1;
    gtk_style_context_add_provider_for_screen(gdk_screen_get_default(), GTK_STYLE_PROVIDER(style),
                                              GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
    g_object_unref(style);

    if (panel) {
        if (!gtk_layer_is_supported())
            return 1;
        gtk_layer_init_for_window(GTK_WINDOW(window));
        gtk_layer_set_layer(GTK_WINDOW(window), GTK_LAYER_SHELL_LAYER_TOP);
        gtk_layer_set_anchor(GTK_WINDOW(window), GTK_LAYER_SHELL_EDGE_TOP, TRUE);
        gtk_layer_set_anchor(GTK_WINDOW(window), GTK_LAYER_SHELL_EDGE_LEFT, TRUE);
        gtk_layer_set_anchor(GTK_WINDOW(window), GTK_LAYER_SHELL_EDGE_RIGHT, TRUE);
        gtk_layer_set_exclusive_zone(GTK_WINDOW(window), 36);
        gtk_window_set_default_size(GTK_WINDOW(window), 1, 36);
    } else {
        GtkWidget* header = gtk_header_bar_new();
        gtk_header_bar_set_title(GTK_HEADER_BAR(header), "Tunix GTK probe");
        gtk_header_bar_set_show_close_button(GTK_HEADER_BAR(header), TRUE);
        gtk_window_set_titlebar(GTK_WINDOW(window), header);
        gtk_window_set_default_size(GTK_WINDOW(window), 720, 400);
        gtk_window_maximize(GTK_WINDOW(window));
    }

    gtk_widget_show_all(window);
    gtk_main();
    return 0;
}
