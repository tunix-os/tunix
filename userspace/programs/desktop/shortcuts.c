#include "desktop.h"
#include <ctype.h>
#include <strings.h>

// The same parser handles compiled defaults, --check-config and reload. A
// replacement becomes visible only after every chord has parsed and sorted.
#define NUMBER(n) "Super+" #n " = workspace " #n "\nSuper+Shift+" #n " = move-workspace " #n "\n"
#define ARROW(k, d) "Super+" k " = snap " d "\nSuper+Shift+" k " = move-monitor " d "\n"
static const char defaults[] =
    "Super+Escape = toggle-terminal\nSuper+Return = terminal\nSuper+space = launcher\n"
    "Super+e = files\n"
    "Alt+Tab = cycle\nAlt+Shift+Tab = cycle-reverse\nAlt+F4 = close\n"
    "Super+Page_Up = workspace previous\nSuper+Page_Down = workspace next\n"
    "Super+Shift+Page_Up = move-workspace previous\nSuper+Shift+Page_Down = move-workspace next\n"
    NUMBER(1) NUMBER(2) NUMBER(3) NUMBER(4) NUMBER(5) NUMBER(6) NUMBER(7) NUMBER(8) NUMBER(9)
    ARROW("Left","left") ARROW("Right","right") ARROW("Up","up") ARROW("Down","down")
    "Super+Ctrl+Home = snap up-left\nSuper+Ctrl+Page_Up = snap up-right\n"
    "Super+Ctrl+End = snap down-left\nSuper+Ctrl+Page_Down = snap down-right\n"
    "Super+f = fullscreen\nSuper+m = maximize\nSuper+h = minimize\n"
    "Super+b = layout toggle\nSuper+v = split toggle\nSuper+Shift+f = floating\n"
    "Super+minus = ratio -5\nSuper+equal = ratio +5\nSuper+x = swap\n"
    "Super+w = overview\nSuper+l = lock\nPrint = screenshot\n"
    "Super+Shift+s = region\nSuper+Shift+p = sharing\n"
    "Super+Shift+r = reload\nSuper+Shift+q = logout\n";

struct Binding {
    uint32_t mods;
    xkb_keysym_t sym;
    char *action, *argument;
    size_t line; // zero for a built-in binding
};

struct Shortcuts {
    struct Binding *items;
    size_t count, capacity;
};

static void release(struct Shortcuts *config) {
    if (!config)
        return;
    for (size_t i = 0; i < config->count; ++i)
        free(config->items[i].action);
    free(config->items);
    free(config);
}

void free_shortcuts(struct Desktop *desktop) {
    release(desktop->bindings);
    desktop->bindings = NULL;
}

static int compare(const void *lhs, const void *rhs) {
    const struct Binding *a = lhs, *b = rhs;
    if (a->mods != b->mods)
        return a->mods < b->mods ? -1 : 1;
    return (a->sym > b->sym) - (a->sym < b->sym);
}

static char *trim(char *s) {
    s += strspn(s, " \t");
    size_t len = strlen(s);
    while (len && isspace((unsigned char)s[len - 1]))
        s[--len] = 0;
    return s;
}

static bool chord(struct Binding *binding, char *s) {
    for (char *separator; (separator = strchr(s, '+')); s = separator + 1) {
        *separator = 0;
        char *word = trim(s);
        uint32_t bit = !strcasecmp(word, "Shift")   ? WLR_MODIFIER_SHIFT
                       : !strcasecmp(word, "Ctrl")  ? WLR_MODIFIER_CTRL
                       : !strcasecmp(word, "Alt")   ? WLR_MODIFIER_ALT
                       : !strcasecmp(word, "Super") ? WLR_MODIFIER_LOGO
                                                    : 0;
        if (!bit || (binding->mods & bit))
            return false;
        binding->mods |= bit;
    }
    char *word = trim(s);
    xkb_keysym_t key = !strcasecmp(word, "Enter")
                           ? XKB_KEY_Return
                           : xkb_keysym_from_name(word, XKB_KEYSYM_CASE_INSENSITIVE);
    binding->sym = xkb_keysym_to_lower(key);
    return key != XKB_KEY_NoSymbol &&
           !(key == XKB_KEY_BackSpace && binding->mods == (WLR_MODIFIER_CTRL | WLR_MODIFIER_ALT));
}

static bool valid(const char *name, const char *arg) {
    static const char *const plain[] = {
        "off",
        "toggle-terminal",
        "terminal",
        "files",
        "launcher",
        "logout",
        "cycle",
        "cycle-reverse",
        "close",
        "fullscreen",
        "maximize",
        "minimize",
        "reload",
        "restore-defaults",
        "pin-workspace",
        "overview",
        "lock",
        "screenshot",
        "region",
        "sharing",
        "revoke-actions",
        "floating",
        "swap",
        NULL,
    };
    for (size_t i = 0; plain[i]; ++i)
        if (!strcmp(name, plain[i]))
            return !*arg;
    if (!strcmp(name, "rename-workspace"))
        return true;
    if (!*arg)
        return false;
    if (!strcmp(name, "workspace") || !strcmp(name, "move-workspace")) {
        if (!strcmp(arg, "next") || !strcmp(arg, "previous"))
            return true;
        errno = 0;
        return strspn(arg, "0123456789") == strlen(arg) && strtoul(arg, NULL, 10) > 0 &&
               errno != ERANGE;
    }
    if (!strcmp(name, "lock-style"))
        return !strcmp(arg, "console") || !strcmp(arg, "night") || !strcmp(arg, "light");
    if (!strcmp(name, "power"))
        return !strcmp(arg, "on") || !strcmp(arg, "off");
    if (!strcmp(name, "monitor-layout"))
        return monitor_order(arg) != BAD_ORDER;
    if (!strcmp(name, "scale"))
        return strspn(arg, "0123456789") == strlen(arg) && strtoul(arg, NULL, 10) > 0 &&
               strtoul(arg, NULL, 10) <= UINT32_MAX / 120;
    if (!strcmp(name, "rotate"))
        return !strcmp(arg, "0") || !strcmp(arg, "90") || !strcmp(arg, "180") ||
               !strcmp(arg, "270");
    if (!strcmp(name, "layout"))
        return !strcmp(arg, "stacking") || !strcmp(arg, "binary") || !strcmp(arg, "toggle");
    if (!strcmp(name, "split"))
        return !strcmp(arg, "horizontal") || !strcmp(arg, "vertical") || !strcmp(arg, "toggle");
    if (!strcmp(name, "ratio")) {
        char *end;
        long n = strtol(arg, &end, 10);
        return !*end && n && n > -100 && n < 100;
    }
    if (!strcmp(name, "move-monitor"))
        return !strcmp(arg, "left") || !strcmp(arg, "right") || !strcmp(arg, "up") ||
               !strcmp(arg, "down");
    struct wlr_box zone;
    return !strcmp(name, "exec") || !strcmp(name, "notify") ||
           (!strcmp(name, "snap") && parse_zone(arg, &zone));
}

static bool parse(struct Shortcuts *config, char *text, size_t line) {
    char *s = trim(text);
    if (!*s || *s == '#')
        return true;
    struct Binding item = {.line = line};
    char *end = strchr(s, '=');
    if (!end)
        return false;
    *end = 0;
    if (!chord(&item, s))
        return false;
    item.action = strdup(trim(end + 1));
    if (!item.action)
        return false;
    item.argument = item.action + strcspn(item.action, " \t");
    if (*item.argument) {
        *item.argument++ = 0;
        item.argument = trim(item.argument);
    }
    if (!valid(item.action, item.argument))
        goto reject;
    if (config->count == config->capacity) {
        size_t size = config->capacity ? config->capacity * 2 : 8;
        if (size > SIZE_MAX / sizeof(item))
            goto reject;
        void *items = realloc(config->items, size * sizeof(item));
        if (!items)
            goto reject;
        config->items = items;
        config->capacity = size;
    }
    config->items[config->count++] = item;
    return true;
reject:
    free(item.action);
    return false;
}

static bool finish(struct Shortcuts *config) {
    struct Binding *items = config->items;
    qsort(items, config->count, sizeof(*items), compare);
    // Validate duplicate chords first so error cleanup still owns every string.
    size_t previous = 0;
    for (size_t i = 0; i < config->count; ++i) {
        if (i && compare(&items[i - 1], &items[i]))
            previous = 0;
        if (!items[i].line)
            continue;
        if (previous) {
            fprintf(stderr, "tvvt-wc: conflicting shortcut on lines %zu and %zu\n", previous,
                    items[i].line);
            return false;
        }
        previous = items[i].line;
    }
    size_t kept = 0;
    for (size_t i = 0; i < config->count; ++i) {
        struct Binding b = items[i];
        if (i + 1 < config->count && !compare(&b, &items[i + 1])) {
            struct Binding other = items[++i];
            free(b.line ? other.action : b.action);
            if (!b.line)
                b = other;
        }
        if (!strcmp(b.action, "off"))
            free(b.action);
        else
            items[kept++] = b;
    }
    config->count = kept;
    return true;
}

static struct Shortcuts *read_config(const char *file, bool optional) {
    struct Shortcuts *config = calloc(1, sizeof(*config));
    char builtin[sizeof(defaults)];
    memcpy(builtin, defaults, sizeof(defaults));
    char *state = NULL;
    if (!config)
        return NULL;
    for (char *s = strtok_r(builtin, "\n", &state); s; s = strtok_r(NULL, "\n", &state))
        if (!parse(config, s, 0))
            goto fail;
    if (file) {
        FILE *input = fopen(file, "r");
        if (!input && !(optional && errno == ENOENT)) {
            perror(file);
            goto fail;
        }
        if (input) {
            char *line = NULL;
            size_t capacity = 0, number = 0;
            ssize_t bytes;
            while ((bytes = getline(&line, &capacity, input)) >= 0) {
                ++number;
                if ((size_t)bytes != strlen(line) || !parse(config, line, number))
                    break;
            }
            bool valid = bytes < 0 && feof(input) && !ferror(input);
            fclose(input);
            free(line);
            if (!valid) {
                fprintf(stderr, "tvvt-wc: invalid shortcut at %s line %zu\n", file, number);
                goto fail;
            }
        }
    }
    if (finish(config))
        return config;
fail:
    release(config);
    return NULL;
}

int check_shortcuts(const char *file) {
    struct Shortcuts *config = read_config(file, false);
    if (!config)
        return 1;
    release(config);
    return 0;
}

int list_shortcuts(void) {
    return fputs(defaults, stdout) < 0;
}

static bool replace(struct Desktop *desktop, struct Shortcuts *next) {
    if (!next)
        return false;
    revoke_actions(desktop);
    release(desktop->bindings);
    desktop->bindings = next;
    return true;
}

bool load_shortcuts(struct Desktop *desktop) {
    const char *home = getenv("HOME"), *dir = getenv("XDG_CONFIG_HOME");
    char *file = NULL;
    if (dir && *dir == '/')
        asprintf(&file, "%s/tvvt-wc/shortcuts.conf", dir);
    else if (home && *home == '/')
        asprintf(&file, "%s/.config/tvvt-wc/shortcuts.conf", home);
    struct Shortcuts *next = read_config(file, true);
    free(file);
    return replace(desktop, next) ||
           (!desktop->bindings && replace(desktop, read_config(NULL, false)));
}

bool action_configured(struct Desktop *desktop, const char *name) {
    struct Shortcuts *config = desktop->bindings;
    for (size_t i = 0; config && i < config->count; ++i)
        if (!strcmp(config->items[i].action, "notify") && !strcmp(config->items[i].argument, name))
            return true;
    return false;
}

bool handle_shortcut(struct Desktop *desktop, struct wlr_keyboard *device, uint32_t keycode) {
    const uint32_t mods =
        wlr_keyboard_get_modifiers(device) &
        (WLR_MODIFIER_SHIFT | WLR_MODIFIER_CTRL | WLR_MODIFIER_ALT | WLR_MODIFIER_LOGO);
    if (keycode == 14 /* evdev KEY_BACKSPACE */ && mods == (WLR_MODIFIER_CTRL | WLR_MODIFIER_ALT)) {
        wl_display_terminate(desktop->display);
        return true;
    }
    // Match the unshifted symbol in the active layout. Caps Lock, Num Lock
    // and Shift's transformation of digits must not change a binding.
    const xkb_keysym_t *syms;
    xkb_layout_index_t layout = xkb_state_key_get_layout(device->xkb_state, keycode + 8);
    if (xkb_keymap_key_get_syms_by_level(device->keymap, keycode + 8, layout, 0, &syms) != 1)
        return desktop->prompt || desktop->region || desktop->overview;
    struct Binding key = {.mods = mods, .sym = xkb_keysym_to_lower(syms[0])};
    struct Shortcuts *config = desktop->bindings;
    struct Binding *b = bsearch(&key, config->items, config->count, sizeof(key), compare);
    if (b && !strcmp(b->action, "lock")) {
        protect_login(desktop);
        return true;
    }
    if (desktop->overview) {
        if (b && !strcmp(b->action, "overview"))
            close_overview(desktop);
        else
            overview_key(desktop, key.sym, mods);
        return true;
    }
    if (desktop->region) {
        if (key.sym == XKB_KEY_Escape)
            cancel_region(desktop);
        return true;
    }
    if (desktop->prompt) {
        prompt_key(desktop, device, keycode);
        return true;
    }
    if (desktop->launcher) {
        if (b && (!strcmp(b->action, "launcher") || !strcmp(b->action, "close"))) {
            close_launcher(desktop);
            return true;
        }
        return false;
    }
    if (!b || desktop->input.inhibited || desktop->input.seat->drag)
        return false;
    // Only bindings from the local config can pass text to the shell.
    if (!strcmp(b->action, "exec"))
        spawn_application(desktop, NULL, b->argument);
    else if (!strcmp(b->action, "notify"))
        notify_action(desktop, b->argument);
    else if (!strcmp(b->action, "restore-defaults"))
        replace(desktop, read_config(NULL, false));
    else
        desktop_action(desktop, b->action, b->argument);
    return true;
}
