#include <gdk/gdkwayland.h>
#include <gtk/gtk.h>
#include <glib/gstdio.h>
#include <ft2build.h>
#include FT_FREETYPE_H

#include "tvvt_config.h"
#include "tunix-appearance-v1-client.h"
#include "tvvt-shell-v1-client.h"

enum { MIB = 1024 * 1024 };

struct Window {
    GtkWidget *window, *pages, *status, *preview;
    GtkWidget* login_panel;
    int saved_panel;
    GtkWidget *panel, *decoration, *font, *pixels, *foreground, *background;
    GtkWidget *bold, *bold_bright, *history, *cursor, *blink;
    GtkWidget *frame_style, *accent, *antialias, *big_terminal, *shadows, *reduced_motion;
    size_t history_bytes;
    uint32_t preview_bright;
};

static const char appearance_style[] =
    ".appearance-page { background-color: #f1f4f8; }"
    ".settings-card { background-color: #ffffff; border: 1px solid #d4dce7;"
    " border-radius: 5px; padding: 12px; }"
    ".settings-heading { color: #192d42; font-weight: bold; font-size: 17px; }"
    ".settings-description { color: #52657a; }"
    ".appearance-error { color: #ae271c; font-weight: bold; }"
    ".terminal-preview { border-radius: 6px; }";

struct Request {
    const struct wl_interface* interface;
    void* object;
};

static void registry_global(void* data, struct wl_registry* registry, uint32_t name,
                            const char* interface, uint32_t version) {
    (void)version;
    struct Request* request = data;
    if (!request->object && !strcmp(interface, request->interface->name))
        request->object = wl_registry_bind(registry, name, request->interface, 1);
}

static void registry_removed(void* data, struct wl_registry* registry, uint32_t name) {
    (void)data;
    (void)registry;
    (void)name;
}

/** Borrow GTK's session connection so an application cannot accidentally
 * reload a different display selected by an environment change. */
static bool notify_session(GtkWidget* widget, bool share) {
    GdkDisplay* gdk = gtk_widget_get_display(widget);
    if (!GDK_IS_WAYLAND_DISPLAY(gdk))
        return false;
    struct wl_display* display = gdk_wayland_display_get_wl_display(gdk);
    struct wl_event_queue* queue = wl_display_create_queue(display);
    if (!queue)
        return false;
    static const struct wl_registry_listener listener = {registry_global, registry_removed};
    struct Request request = {.interface = share ? &tvvt_settings_v1_interface : &tunix_appearance_v1_interface};
    struct wl_registry* registry = wl_display_get_registry(display);
    if (registry) {
        wl_proxy_set_queue((struct wl_proxy*)registry, queue);
        wl_registry_add_listener(registry, &listener, &request);
    }
    bool sent = registry && wl_display_roundtrip_queue(display, queue) >= 0 && request.object;
    if (request.object && share) {
        if (sent)
            tvvt_settings_v1_review_sharing(request.object);
        tvvt_settings_v1_destroy(request.object);
    } else if (request.object) {
        if (sent)
            tunix_appearance_v1_reload(request.object);
        tunix_appearance_v1_destroy(request.object);
    }
    if (registry)
        wl_registry_destroy(registry);
    if (sent && wl_display_flush(display) < 0 && errno != EAGAIN)
        sent = false;
    wl_event_queue_destroy(queue);
    return sent;
}

static void add_class(GtkWidget* widget, const char* name) {
    gtk_style_context_add_class(gtk_widget_get_style_context(widget), name);
}

static GtkWidget* label(const char* text) {
    GtkWidget* widget = gtk_label_new(text);
    gtk_label_set_xalign(GTK_LABEL(widget), 0);
    gtk_label_set_line_wrap(GTK_LABEL(widget), true);
    return widget;
}

static GtkWidget* card(GtkWidget* page, const char* title, const char* description) {
    GtkWidget* box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
    add_class(box, "settings-card");
    gtk_box_pack_start(GTK_BOX(page), box, false, false, 0);
    GtkWidget* heading = label(title);
    add_class(heading, "settings-heading");
    gtk_box_pack_start(GTK_BOX(box), heading, false, false, 0);
    GtkWidget* description_label = label(description);
    add_class(description_label, "settings-description");
    gtk_box_pack_start(GTK_BOX(box), description_label, false, false, 0);
    GtkWidget* grid = gtk_grid_new();
    gtk_grid_set_row_spacing(GTK_GRID(grid), 10);
    gtk_grid_set_column_spacing(GTK_GRID(grid), 16);
    gtk_widget_set_margin_top(grid, 7);
    gtk_box_pack_start(GTK_BOX(box), grid, false, false, 0);
    return grid;
}

static GtkWidget* page(GtkWidget* stack, const char* id, const char* title) {
    GtkWidget* scroll = gtk_scrolled_window_new(NULL, NULL);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroll), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    GtkWidget* box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 12);
    gtk_widget_set_margin_start(box, 18);
    gtk_widget_set_margin_end(box, 18);
    gtk_widget_set_margin_top(box, 18);
    gtk_widget_set_margin_bottom(box, 18);
    gtk_container_add(GTK_CONTAINER(scroll), box);
    gtk_stack_add_titled(GTK_STACK(stack), scroll, id, title);
    return box;
}

static void row(GtkWidget* grid, int index, const char* title, GtkWidget* widget) {
    GtkWidget* caption = gtk_label_new_with_mnemonic(title);
    gtk_widget_set_halign(caption, GTK_ALIGN_START);
    gtk_label_set_mnemonic_widget(GTK_LABEL(caption), widget);
    gtk_grid_attach(GTK_GRID(grid), caption, 0, index, 1, 1);
    gtk_widget_set_hexpand(widget, true);
    gtk_grid_attach(GTK_GRID(grid), widget, 1, index, 1, 1);
}

static GtkWidget* theme_choice(const char* default_name) {
    GtkWidget* combo = gtk_combo_box_text_new();
    const char* names[] = {default_name, "Midnight", "Light", "Forest"};
    for (unsigned i = 0; i < G_N_ELEMENTS(names); ++i)
        gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(combo), appearance_theme_id((enum appearance_theme)i), names[i]);
    return combo;
}

/** The launcher reads one panel name at login. Keep this preference separate
 * from the live overlay so applying colors cannot restart the active panel or
 * overwrite a concurrent tvvt-shell --select command. */
static GtkWidget* login_panel_choice(struct Window* ui, bool quickshell) {
    GtkWidget* choice = gtk_combo_box_text_new();
    GtkComboBoxText* names = GTK_COMBO_BOX_TEXT(choice);
    gtk_combo_box_text_append(names, "default", "System default");
    if (quickshell)
        gtk_combo_box_text_append(names, "quickshell", "Quickshell");
    if (g_file_test("/usr/bin/waybar", G_FILE_TEST_IS_EXECUTABLE))
        gtk_combo_box_text_append(names, "waybar", "Waybar");
    gtk_combo_box_text_append(names, "none", "No panel");
    gtk_combo_box_set_active(GTK_COMBO_BOX(choice), 0);

    g_autofree char* path = g_build_filename(g_get_user_config_dir(), "tvvt-wc", "panel", NULL);
    if (g_file_test(path, G_FILE_TEST_IS_REGULAR)) {
        FILE* file = fopen(path, "r");
        if (file) {
            char name[sizeof("quickshell\n")];
            if (fgets(name, sizeof(name), file)) {
                name[strcspn(name, "\n")] = 0;
                gtk_combo_box_set_active_id(GTK_COMBO_BOX(choice), name);
            }
            fclose(file);
        }
    }
    ui->saved_panel = gtk_combo_box_get_active(GTK_COMBO_BOX(choice));
    return choice;
}

static bool save_login_panel(struct Window* ui) {
    GtkComboBox* choice = GTK_COMBO_BOX(ui->login_panel);
    int selected = gtk_combo_box_get_active(choice);
    if (selected == ui->saved_panel)
        return true;
    g_autofree char* dir = g_build_filename(g_get_user_config_dir(), "tvvt-wc", NULL);
    g_autofree char* path = g_build_filename(dir, "panel", NULL);
    const char* name = gtk_combo_box_get_active_id(choice);
    if (!name)
        return false;
    if (!strcmp(name, "default")) {
        if (g_unlink(path) && errno != ENOENT)
            return false;
    } else {
        g_autofree char* line = g_strconcat(name, "\n", NULL);
        if (g_mkdir_with_parents(dir, 0700) ||
            !g_file_set_contents_full(path, line, -1, G_FILE_SET_CONTENTS_CONSISTENT, 0600, NULL))
            return false;
    }
    ui->saved_panel = selected;
    return true;
}

static uint32_t color_value(GtkWidget* button) {
    GdkRGBA rgba;
    gtk_color_chooser_get_rgba(GTK_COLOR_CHOOSER(button), &rgba);
    return ((uint32_t)(rgba.red * 255 + 0.5) << 16) |
           ((uint32_t)(rgba.green * 255 + 0.5) << 8) | (uint32_t)(rgba.blue * 255 + 0.5);
}

static void set_color(GtkWidget* button, uint32_t rgb) {
    const GdkRGBA rgba = {(rgb >> 16) / 255., ((rgb >> 8) & 255) / 255., (rgb & 255) / 255., 1};
    gtk_color_chooser_set_rgba(GTK_COLOR_CHOOSER(button), &rgba);
}

static void update_preview(GtkWidget* widget, gpointer data) {
    (void)widget;
    struct Window* ui = data;
    const unsigned pixels = gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(ui->pixels));
    const bool bold = gtk_switch_get_active(GTK_SWITCH(ui->bold));
    const uint32_t foreground = color_value(ui->foreground);
    const uint32_t emphasis = gtk_switch_get_active(GTK_SWITCH(ui->bold_bright)) ? ui->preview_bright : foreground;
    char preview[512];
    snprintf(preview, sizeof(preview),
             "<span foreground=\"#%06x\" background=\"#%06x\" font_family=\"monospace\" "
             "size=\"%u\"> <span foreground=\"#%06x\">%sTunix Virtual VT%s</span>  •  Aa 123  λ </span>",
             foreground, color_value(ui->background), (pixels < 32 ? pixels : 32) * PANGO_SCALE,
             emphasis, bold ? "<b>" : "", bold ? "</b>" : "");
    gtk_label_set_markup(GTK_LABEL(ui->preview), preview);
}

static void update_bold_preview(GtkSwitch* widget, GParamSpec* property, gpointer data) {
    (void)property;
    update_preview(GTK_WIDGET(widget), data);
}

static void update_status(struct Window* ui, const char* text, bool error) {
    gtk_label_set_text(GTK_LABEL(ui->status), text);
    GtkStyleContext* context = gtk_widget_get_style_context(ui->status);
    if (error)
        gtk_style_context_add_class(context, "appearance-error");
    else
        gtk_style_context_remove_class(context, "appearance-error");
}

static void review_sharing(GtkButton* button, gpointer data) {
    (void)button;
    struct Window* ui = data;
    if (!notify_session(ui->window, true))
        update_status(ui, "This session does not support screen sharing.", true);
}

static void read_controls(struct Window* ui, bool defaults) {
    struct tvvt_config config = {0};
    struct appearance_themes themes = appearance_defaults();
    if (defaults) {
        tvvt_defaults(&config);
        gtk_combo_box_set_active(GTK_COMBO_BOX(ui->login_panel), 0);
    } else {
        tvvt_load(&config);
        themes = appearance_get_themes();
    }
    gtk_combo_box_set_active(GTK_COMBO_BOX(ui->panel), themes.panel);
    gtk_combo_box_set_active(GTK_COMBO_BOX(ui->decoration), themes.frame);
    gtk_switch_set_active(GTK_SWITCH(ui->big_terminal), themes.big_terminal);
    gtk_switch_set_active(GTK_SWITCH(ui->shadows), themes.shadows);
    gtk_switch_set_active(GTK_SWITCH(ui->reduced_motion), themes.reduced_motion);
    gtk_combo_box_set_active(GTK_COMBO_BOX(ui->frame_style), themes.style);
    set_color(ui->accent, themes.accent);
    gtk_combo_box_set_active(GTK_COMBO_BOX(ui->antialias), config.antialias);
    gtk_entry_set_text(GTK_ENTRY(ui->font), config.font);
    gtk_spin_button_set_value(GTK_SPIN_BUTTON(ui->pixels), config.pixels);
    set_color(ui->foreground, config.colors[7]);
    set_color(ui->background, config.colors[0]);
    ui->preview_bright = config.colors[15];
    gtk_switch_set_active(GTK_SWITCH(ui->bold), config.bold);
    gtk_switch_set_active(GTK_SWITCH(ui->bold_bright), config.bold_bright);
    gtk_spin_button_set_value(GTK_SPIN_BUTTON(ui->history), (double)config.history_bytes / MIB);
    ui->history_bytes = config.history_bytes;
    gtk_combo_box_set_active_id(GTK_COMBO_BOX(ui->cursor),
        config.cursor == TU_CURSOR_BLOCK ? "block" : config.cursor == TU_CURSOR_BAR ? "bar" : "underline");
    gtk_switch_set_active(GTK_SWITCH(ui->blink), config.blink);
    update_preview(NULL, ui);
}

static void reset(GtkButton* button, gpointer data) {
    (void)button;
    struct Window* ui = data;
    read_controls(ui, true);
    update_status(ui, "Defaults are ready to apply.", false);
}

static void choose_font(GtkButton* button, gpointer data) {
    (void)button;
    struct Window* ui = data;
    GtkWidget* dialog = gtk_file_chooser_dialog_new("Choose Terminal Font", GTK_WINDOW(ui->window),
        GTK_FILE_CHOOSER_ACTION_OPEN, "_Cancel", GTK_RESPONSE_CANCEL, "_Select", GTK_RESPONSE_ACCEPT, NULL);
    GtkFileFilter* filter = gtk_file_filter_new();
    gtk_file_filter_set_name(filter, "Font files");
    gtk_file_filter_add_pattern(filter, "*.ttf");
    gtk_file_filter_add_pattern(filter, "*.otf");
    gtk_file_filter_add_pattern(filter, "*.ttc");
    gtk_file_chooser_add_filter(GTK_FILE_CHOOSER(dialog), filter);
    gtk_file_chooser_set_filename(GTK_FILE_CHOOSER(dialog), gtk_entry_get_text(GTK_ENTRY(ui->font)));
    if (gtk_dialog_run(GTK_DIALOG(dialog)) == GTK_RESPONSE_ACCEPT) {
        gchar* path = gtk_file_chooser_get_filename(GTK_FILE_CHOOSER(dialog));
        if (path)
            gtk_entry_set_text(GTK_ENTRY(ui->font), path);
        g_free(path);
    }
    gtk_widget_destroy(dialog);
}

static bool usable_font(GtkWidget* widget, const char* path, unsigned pixels) {
    if (*path != '/' || strlen(path) >= PATH_MAX || strpbrk(path, "\r\n") ||
        (strlen(path) && strchr(" \t", path[strlen(path) - 1])))
        return false;
    GdkDisplay* display = gtk_widget_get_display(widget);
    GdkMonitor* monitor = gdk_display_get_monitor_at_window(display, gtk_widget_get_window(widget));
    GdkRectangle area = {0};
    if (monitor)
        gdk_monitor_get_workarea(monitor, &area);
    FT_Library library;
    if (FT_Init_FreeType(&library))
        return false;
    FT_Face face;
    bool valid = false;
    if (!FT_New_Face(library, path, 0, &face)) {
        if (!FT_Set_Pixel_Sizes(face, 0, pixels)) {
            const FT_Size_Metrics* metrics = &face->size->metrics;
            const long width = (metrics->max_advance + 32) >> 6;
            const long height = ((metrics->ascender + 63) >> 6) + ((-metrics->descender + 63) >> 6);
            valid = width > 0 && height > 0 &&
                (!monitor || (width < area.width && height < area.height));
        }
        FT_Done_Face(face);
    }
    FT_Done_FreeType(library);
    return valid;
}

static void remember_value(void* table, const char* key, const char* value) {
    g_hash_table_replace(table, g_strdup(key), g_strdup(value));
}

static void store_number(GHashTable* settings, const char* key, size_t value) {
    g_hash_table_replace(settings, g_strdup(key), g_strdup_printf("%zu", value));
}

static void store_color(GHashTable* settings, const char* key, GtkWidget* widget) {
    g_hash_table_replace(settings, g_strdup(key), g_strdup_printf("#%06x", color_value(widget)));
}

static void apply(GtkButton* button, gpointer data) {
    (void)button;
    struct Window* ui = data;
    gtk_spin_button_update(GTK_SPIN_BUTTON(ui->history));
    gtk_spin_button_update(GTK_SPIN_BUTTON(ui->pixels));
    const char* font = gtk_entry_get_text(GTK_ENTRY(ui->font));
    const unsigned pixels = gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(ui->pixels));
    if (!usable_font(ui->window, font, pixels)) {
        gtk_stack_set_visible_child_name(GTK_STACK(ui->pages), "terminal");
        update_status(ui, "Choose a readable font file that supports the selected size.", true);
        gtk_widget_grab_focus(ui->font);
        return;
    }
    char path[PATH_MAX];
    if (!appearance_path(path, sizeof(path))) {
        update_status(ui, "Could not locate your configuration directory.", true);
        return;
    }
    gchar* directory = g_path_get_dirname(path);
    const int mkdir_result = g_mkdir_with_parents(directory, 0700);
    g_free(directory);
    if (mkdir_result) {
        update_status(ui, g_strerror(errno), true);
        return;
    }
    GHashTable* settings = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
    appearance_read(path, "", remember_value, settings);
    remember_value(settings, "waybar", gtk_combo_box_get_active_id(GTK_COMBO_BOX(ui->panel)));
    remember_value(settings, "decorations", gtk_combo_box_get_active_id(GTK_COMBO_BOX(ui->decoration)));
    remember_value(settings, "shadows", gtk_switch_get_active(GTK_SWITCH(ui->shadows)) ? "on" : "off");
    remember_value(settings, "reduced_motion", gtk_switch_get_active(GTK_SWITCH(ui->reduced_motion)) ? "on" : "off");
    remember_value(settings, "big_terminal", gtk_switch_get_active(GTK_SWITCH(ui->big_terminal)) ? "on" : "off");
    remember_value(settings, "frame_style", gtk_combo_box_get_active_id(GTK_COMBO_BOX(ui->frame_style)));
    store_color(settings, "accent", ui->accent);
    remember_value(settings, "terminal.antialias", gtk_combo_box_get_active_id(GTK_COMBO_BOX(ui->antialias)));
    remember_value(settings, "terminal.font", font);
    store_number(settings, "terminal.pixels", pixels);
    store_number(settings, "terminal.history_bytes", ui->history_bytes);
    store_number(settings, "terminal.bold", gtk_switch_get_active(GTK_SWITCH(ui->bold)));
    store_number(settings, "terminal.bold_bright", gtk_switch_get_active(GTK_SWITCH(ui->bold_bright)));
    store_number(settings, "terminal.blink", gtk_switch_get_active(GTK_SWITCH(ui->blink)));
    remember_value(settings, "terminal.cursor", gtk_combo_box_get_active_id(GTK_COMBO_BOX(ui->cursor)));
    // These names alias the default foreground/background palette slots.
    g_hash_table_remove(settings, "terminal.color0");
    g_hash_table_remove(settings, "terminal.color7");
    store_color(settings, "terminal.foreground", ui->foreground);
    store_color(settings, "terminal.background", ui->background);

    GString* contents = g_string_new("# Tunix desktop appearance\n");
    GList* keys = g_hash_table_get_keys(settings);
    keys = g_list_sort(keys, (GCompareFunc)strcmp);
    for (const GList* key = keys; key; key = key->next)
        g_string_append_printf(contents, "%s=%s\n", (const char*)key->data,
                               (const char*)g_hash_table_lookup(settings, key->data));
    g_list_free(keys);
    GError* error = NULL;
    const bool saved = g_file_set_contents_full(path, contents->str, contents->len,
                                               G_FILE_SET_CONTENTS_CONSISTENT, 0600, &error);
    g_string_free(contents, true);
    g_hash_table_destroy(settings);
    if (!saved) {
        update_status(ui, error->message, true);
        g_error_free(error);
    } else if (!save_login_panel(ui)) {
        notify_session(ui->window, false);
        update_status(ui, "Appearance saved. Could not save the panel for the next login.", true);
    } else if (notify_session(ui->window, false))
        update_status(ui, "Appearance settings saved. Desktop refresh requested.", false);
    else
        update_status(ui, "Settings saved for the next TVVT desktop session.", false);
}

static void history_changed(GtkSpinButton* widget, gpointer data) {
    struct Window* ui = data;
    const double mib = gtk_spin_button_get_value(widget);
    ui->history_bytes = (size_t)mib * MIB;
}

static gboolean window_key(GtkWidget* widget, GdkEventKey* event, gpointer data) {
    struct Window* ui = data;
    if (!(event->state & GDK_CONTROL_MASK))
        return FALSE;
    if (event->keyval == GDK_KEY_w)
        gtk_window_close(GTK_WINDOW(widget));
    else if (event->keyval == GDK_KEY_Page_Down || event->keyval == GDK_KEY_Page_Up) {
        // Keep keyboard traversal in the same order as the header switcher.
        GtkStack* stack = GTK_STACK(ui->pages);
        GList* pages = gtk_container_get_children(GTK_CONTAINER(stack));
        GList* at = g_list_find(pages, gtk_stack_get_visible_child(stack));
        if (at) {
            GList* next = event->keyval == GDK_KEY_Page_Down
                              ? (at->next ? at->next : pages)
                              : (at->prev ? at->prev : g_list_last(pages));
            gtk_stack_set_visible_child(stack, GTK_WIDGET(next->data));
        }
        g_list_free(pages);
    } else
        return FALSE;
    return TRUE;
}

static void close_window(GtkWidget* widget, gpointer data) {
    (void)widget;
    (void)data;
    gtk_main_quit();
}

int main(int argc, char** argv) {
    if (!gtk_init_check(&argc, &argv)) {
        fputs("tunix-appearance: no graphical session available\n", stderr);
        return 1;
    }
    g_set_application_name("Appearance");
    gdk_set_program_class("tunix-appearance");
    struct Window ui = {0};
    ui.window = gtk_window_new(GTK_WINDOW_TOPLEVEL);
    gtk_window_set_title(GTK_WINDOW(ui.window), "Appearance");
    gtk_window_set_default_size(GTK_WINDOW(ui.window), 690, 570);
    g_signal_connect(ui.window, "destroy", G_CALLBACK(close_window), NULL);
    g_signal_connect(ui.window, "key-press-event", G_CALLBACK(window_key), &ui);
    add_class(ui.window, "appearance-page");

    GtkCssProvider* provider = gtk_css_provider_new();
    gtk_css_provider_load_from_data(provider, appearance_style, -1, NULL);
    gtk_style_context_add_provider_for_screen(gtk_widget_get_screen(ui.window),
                                            GTK_STYLE_PROVIDER(provider), GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
    g_object_unref(provider);

    GtkWidget* shell = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_container_add(GTK_CONTAINER(ui.window), shell);
    GtkWidget* stack = ui.pages = gtk_stack_new();
    gtk_box_pack_start(GTK_BOX(shell), stack, true, true, 0);

    GtkWidget* header = gtk_header_bar_new();
    gtk_header_bar_set_show_close_button(GTK_HEADER_BAR(header), true);
    gtk_header_bar_set_title(GTK_HEADER_BAR(header), "Appearance");
    GtkWidget* switcher = gtk_stack_switcher_new();
    gtk_stack_switcher_set_stack(GTK_STACK_SWITCHER(switcher), GTK_STACK(stack));
    gtk_header_bar_set_custom_title(GTK_HEADER_BAR(header), switcher);
    gtk_window_set_titlebar(GTK_WINDOW(ui.window), header);

    GtkWidget* desktop = page(stack, "desktop", "Desktop");
    GtkWidget* themes = card(desktop, "Desktop themes",
                             "The accent color follows your windows, panel and GTK controls.");
    ui.frame_style = gtk_combo_box_text_new();
    gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(ui.frame_style), "classic", "Classic");
    gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(ui.frame_style), "trace", "Trace · hairline");
    gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(ui.frame_style), "vector", "Vector · angled details");
    ui.accent = gtk_color_button_new();
    gtk_widget_set_halign(ui.accent, GTK_ALIGN_START);
    gtk_color_button_set_title(GTK_COLOR_BUTTON(ui.accent), "Desktop Accent Color");
    ui.decoration = theme_choice("Follow TVVT");
    row(themes, 0, "Title bar _palette", ui.decoration);
    row(themes, 1, "_Frame style", ui.frame_style);
    row(themes, 2, "A_ccent color", ui.accent);
    ui.shadows = gtk_switch_new();
    ui.reduced_motion = gtk_switch_new();
    gtk_widget_set_halign(ui.shadows, GTK_ALIGN_START);
    gtk_widget_set_halign(ui.reduced_motion, GTK_ALIGN_START);
    row(themes, 3, "Window sha_dows", ui.shadows);
    row(themes, 4, "Reduce _motion", ui.reduced_motion);

    const bool quickshell = g_file_test("/usr/bin/tvvt-shell", G_FILE_TEST_IS_EXECUTABLE) &&
                            g_file_test("/usr/bin/quickshell", G_FILE_TEST_IS_EXECUTABLE);
    GtkWidget* panels = card(desktop, "Panel",
                             quickshell ? "Click the Quickshell clock to choose Orbit, Bloom or Vector."
                                        : "Choose which panel starts with the desktop.");
    ui.login_panel = login_panel_choice(&ui, quickshell);
    row(panels, 0, "Panel at next _login", ui.login_panel);
    ui.panel = theme_choice("Follow Waybar");
    row(panels, 1, "_Waybar palette", ui.panel);

    GtkWidget* terminal = page(stack, "terminal", "Terminal");
    GtkWidget* wallpaper = card(terminal, "Desktop background",
                                "Keep a terminal on each monitor. Turning it off hides running shells.");
    ui.big_terminal = gtk_switch_new();
    gtk_widget_set_halign(ui.big_terminal, GTK_ALIGN_START);
    row(wallpaper, 0, "Show the Big _Terminal", ui.big_terminal);
    GtkWidget* text = card(terminal, "Text and colors",
                            "Set the font and colors of the desktop terminal. Applications can still choose their own colors.");
    GtkWidget* font_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    ui.font = gtk_entry_new();
    gtk_entry_set_width_chars(GTK_ENTRY(ui.font), 22);
    gtk_widget_set_hexpand(ui.font, true);
    gtk_box_pack_start(GTK_BOX(font_row), ui.font, true, true, 0);
    GtkWidget* browse = gtk_button_new_with_label("Browse…");
    gtk_box_pack_start(GTK_BOX(font_row), browse, false, false, 0);
    g_signal_connect(browse, "clicked", G_CALLBACK(choose_font), &ui);
    row(text, 0, "Font file", font_row);
    ui.pixels = gtk_spin_button_new_with_range(4, USHRT_MAX, 1);
    row(text, 1, "Font _size (px)", ui.pixels);
    ui.foreground = gtk_color_button_new();
    gtk_color_button_set_title(GTK_COLOR_BUTTON(ui.foreground), "Terminal Text Color");
    row(text, 2, "Text color", ui.foreground);
    ui.background = gtk_color_button_new();
    gtk_color_button_set_title(GTK_COLOR_BUTTON(ui.background), "Terminal Background Color");
    row(text, 3, "Background color", ui.background);
    ui.bold = gtk_switch_new();
    gtk_widget_set_halign(ui.bold, GTK_ALIGN_START);
    row(text, 4, "Draw _bold glyphs", ui.bold);
    ui.bold_bright = gtk_switch_new();
    gtk_widget_set_halign(ui.bold_bright, GTK_ALIGN_START);
    row(text, 5, "Show bold text in br_ight color", ui.bold_bright);
    ui.antialias = gtk_combo_box_text_new();
    const char* antialias_labels[] = {"Grayscale", "Off · sharp pixels", "Subpixel RGB", "Subpixel BGR"};
    for (unsigned mode = TVVT_AA_GRAY; mode <= TVVT_AA_BGR; ++mode)
        gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(ui.antialias),
                                  tvvt_antialias_id((enum tvvt_antialias)mode), antialias_labels[mode]);
    row(text, 6, "Antialiasin_g", ui.antialias);
    ui.preview = gtk_label_new(NULL);
    add_class(ui.preview, "terminal-preview");
    gtk_label_set_ellipsize(GTK_LABEL(ui.preview), PANGO_ELLIPSIZE_END);
    gtk_widget_set_margin_top(ui.preview, 4);
    gtk_grid_attach(GTK_GRID(text), ui.preview, 1, 7, 1, 1);
    g_signal_connect(ui.foreground, "color-set", G_CALLBACK(update_preview), &ui);
    g_signal_connect(ui.background, "color-set", G_CALLBACK(update_preview), &ui);
    g_signal_connect(ui.pixels, "value-changed", G_CALLBACK(update_preview), &ui);
    g_signal_connect(ui.bold, "notify::active", G_CALLBACK(update_bold_preview), &ui);
    g_signal_connect(ui.bold_bright, "notify::active", G_CALLBACK(update_bold_preview), &ui);

    GtkWidget* behavior = card(terminal, "Cursor and scrollback",
                                "Scrollback grows as needed. A limit of zero turns off history.");
    ui.cursor = gtk_combo_box_text_new();
    gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(ui.cursor), "underline", "Underline");
    gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(ui.cursor), "block", "Block");
    gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(ui.cursor), "bar", "Bar");
    row(behavior, 0, "Cursor", ui.cursor);
    ui.blink = gtk_switch_new();
    gtk_widget_set_halign(ui.blink, GTK_ALIGN_START);
    row(behavior, 1, "Blink cursor", ui.blink);
    ui.history = gtk_spin_button_new_with_range(0, (double)(SIZE_MAX / MIB), 1);
    row(behavior, 2, "Sc_rollback (MiB)", ui.history);
    g_signal_connect(ui.history, "value-changed", G_CALLBACK(history_changed), &ui);

    GtkWidget* sharing = page(stack, "sharing", "Sharing");
    GtkWidget* permissions = card(sharing, "Screen sharing",
        "TVVT asks before sharing a monitor. Choose one frame or a stream. "
        "Locking the desktop stops every share.");
    GtkWidget* review = gtk_button_new_with_mnemonic("Re_view shares…");
    g_signal_connect(review, "clicked", G_CALLBACK(review_sharing), &ui);
    row(permissions, 0, "Active permissions", review);

    GtkWidget* footer = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
    gtk_widget_set_margin_start(footer, 18);
    gtk_widget_set_margin_end(footer, 18);
    gtk_widget_set_margin_top(footer, 8);
    gtk_widget_set_margin_bottom(footer, 10);
    gtk_box_pack_end(GTK_BOX(shell), footer, false, false, 0);
    ui.status = label("");
    add_class(ui.status, "settings-description");
    gtk_box_pack_start(GTK_BOX(footer), ui.status, true, true, 0);
    GtkWidget* defaults = gtk_button_new_with_label("Restore Defaults");
    gtk_box_pack_start(GTK_BOX(footer), defaults, false, false, 0);
    g_signal_connect(defaults, "clicked", G_CALLBACK(reset), &ui);
    GtkWidget* save = gtk_button_new_with_mnemonic("_Apply");
    add_class(save, "suggested-action");
    gtk_box_pack_start(GTK_BOX(footer), save, false, false, 0);
    g_signal_connect(save, "clicked", G_CALLBACK(apply), &ui);

    read_controls(&ui, false);
    gtk_widget_show_all(ui.window);
    gtk_stack_set_visible_child_name(GTK_STACK(stack), "desktop");
    gtk_main();
    return 0;
}
