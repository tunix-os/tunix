// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

// Desktop association helpers. Let GIO handle MIME aliases, XDG precedence,
// D-Bus activation and Exec field codes on the current login's session bus.
#include <gio/gdesktopappinfo.h>
#include <locale.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

static int failure(const char* name, GError* error) {
    int code = g_error_matches(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND) ? 2 : 4;
    fprintf(stderr, "%s: %s\n", name, error ? error->message : "no suitable application");
    g_clear_error(&error);
    return code;
}

static int open_location(const char* location) {
    g_autoptr(GFile) file = g_file_new_for_commandline_arg(location);
    g_autofree char* uri = g_file_get_uri(file);
    GError* error = NULL;
    if (uri && g_app_info_launch_default_for_uri(uri, NULL, &error))
        return 0;
    return failure(location, error);
}

// GLib's permanent process-global state belongs in this short-lived
// program, not the QML module. A single invocation parses the entire batch.
// NUL delimiters preserve whitespace, newlines and percent escapes.
static void field(const char* value) {
    if (value)
        fputs(value, stdout);
    fputc(0, stdout);
}

static void describe(const char* path) {
    g_autoptr(GDesktopAppInfo) desktop = g_desktop_app_info_new_from_filename(path);
    GAppInfo* info = desktop ? G_APP_INFO(desktop) : NULL;
    if (!info || g_desktop_app_info_get_is_hidden(desktop) || !g_app_info_should_show(info)) {
        field(NULL);
        return;
    }
    const char* name = g_app_info_get_name(info);
    field(name);
    if (!name || !*name)
        return;
    const char* description = g_app_info_get_description(info);
    const char* generic = g_desktop_app_info_get_generic_name(desktop);
    const char* program = g_app_info_get_executable(info);
    field(description ? description : generic ? generic : program);
    g_autofree char* icon = g_desktop_app_info_get_string(desktop, "Icon");
    field(icon);
    if (generic)
        printf("%s ", generic);
    if (program)
        printf("%s ", program);
    const char* const* keywords = g_desktop_app_info_get_keywords(desktop);
    for (; keywords && *keywords; ++keywords)
        printf("%s ", *keywords);
    field(NULL);
}

static int catalog(void) {
    char* path = NULL;
    size_t capacity = 0;
    ssize_t count;
    while ((count = getdelim(&path, &capacity, 0, stdin)) > 0) {
        if (path[count - 1] || path[0] != '/') {
            free(path);
            return 1;
        }
        describe(path);
    }
    free(path);
    return ferror(stdin) || fflush(stdout) || ferror(stdout);
}

// Resolve the ID again on activation. A per-user override or removal can
// supersede the launcher's index. Never parse an Exec line as shell text.
static int launch(const char* id, gboolean new_window) {
    g_autoptr(GDesktopAppInfo) app = strchr(id, '/') ? NULL : g_desktop_app_info_new(id);
    if (!app || g_desktop_app_info_get_is_hidden(app) || !g_app_info_should_show(G_APP_INFO(app)))
        return failure(id, NULL);
    if (new_window) {
        const char* const* actions = g_desktop_app_info_list_actions(app);
        for (; actions && *actions; ++actions) {
            if (!g_ascii_strcasecmp(*actions, "new-window") ||
                !g_ascii_strcasecmp(*actions, "NewWindow")) {
                g_desktop_app_info_launch_action(app, *actions, NULL);
                return 0;
            }
        }
    }
    // Applications without a dedicated action control their instance policy.
    GError* error = NULL;
    if (g_app_info_launch(G_APP_INFO(app), NULL, NULL, &error))
        return 0;
    return failure(id, error);
}

static int query(const char* what, const char* name) {
    if (!strcmp(what, "default")) {
        g_autoptr(GAppInfo) app = g_app_info_get_default_for_type(name, FALSE);
        if (app && g_app_info_get_id(app))
            puts(g_app_info_get_id(app));
        return 0;
    }
    if (strcmp(what, "filetype"))
        return 1;

    GError* error = NULL;
    g_autoptr(GFile) file = g_file_new_for_commandline_arg(name);
    g_autoptr(GFileInfo) info =
        g_file_query_info(file, G_FILE_ATTRIBUTE_STANDARD_CONTENT_TYPE, 0, NULL, &error);
    if (!info || !g_file_info_get_content_type(info))
        return failure(name, error);
    puts(g_file_info_get_content_type(info));
    return 0;
}

static int set_defaults(const char* id, char** types) {
    g_autoptr(GDesktopAppInfo) app = strchr(id, '/') ? NULL : g_desktop_app_info_new(id);
    if (!app)
        return failure(id, NULL);
    for (; *types; ++types) {
        GError* error = NULL;
        if (!g_app_info_set_as_default_for_type(G_APP_INFO(app), *types, &error))
            return failure(*types, error);
    }
    return 0;
}

int main(int argc, char** argv) {
    setlocale(LC_ALL, "");
    const char* name = strrchr(argv[0], '/');
    name = name ? name + 1 : argv[0];
    if (!strcmp(name, "tvvt-launch")) {
        if (argc == 2 && !strcmp(argv[1], "--catalog"))
            return catalog();
        if (argc == 3 && (!strcmp(argv[1], "--open") || !strcmp(argv[1], "--new")))
            return launch(argv[2], !strcmp(argv[1], "--new"));
        fputs("usage: tvvt-launch --open|--new ID.desktop\n", stderr);
    } else if (!strcmp(name, "xdg-open")) {
        if (argc == 2 && argv[1][0] != '-')
            return open_location(argv[1]);
        if (argc == 3 && !strcmp(argv[1], "--"))
            return open_location(argv[2]);
        fputs("usage: xdg-open [--] FILE|URL\n", stderr);
    } else {
        if (argc == 4 && !strcmp(argv[1], "query")) {
            int status = query(argv[2], argv[3]);
            if (status != 1)
                return status;
        }
        if (argc >= 4 && !strcmp(argv[1], "default"))
            return set_defaults(argv[2], argv + 3);
        fputs("usage: xdg-mime query default TYPE | query filetype FILE\n"
              "       xdg-mime default NAME.desktop TYPE...\n",
              stderr);
    }
    return 1;
}
