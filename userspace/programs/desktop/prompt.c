// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "desktop.h"
#include "tvvt-shell-v1-server.h"

// The prompt sits outside client-controlled layers. It never forwards the
// user's input to the requesting connection or executes a client-supplied
// command. Clients may only ask for one of the configured action names.
struct Prompt {
    struct Output* output;
    struct wlr_scene_tree* tree;
    bool submitted, visible, capture, review;
    struct wlr_scene_buffer* text;
    int width;
    char* line;
    size_t length;
    void (*done)(void* data, bool approved);
    void* data;
};

static void close_prompt(struct Desktop* desktop, bool accept) {
    struct Prompt* prompt = desktop->prompt;
    if (!prompt)
        return;
    desktop->prompt = NULL;
    wlr_scene_node_destroy(&prompt->tree->node);
    if (prompt->done)
        prompt->done(prompt->data, accept);
    else if (accept && prompt->length)
        spawn_application(desktop, NULL, prompt->line);
    free(prompt->line);
    free(prompt);
    if (desktop->running && !desktop->prompt) {
        keyboard_focus(desktop, desktop->input.layer_focus);
        update_pointer(desktop, probe_clock() / 1000000);
    }
}

void cancel_prompt(struct Desktop* desktop) {
    close_prompt(desktop, false);
}

void dismiss_prompt(struct Desktop* desktop, void* data) {
    if (desktop->prompt && desktop->prompt->data == data) {
        desktop->prompt->done = NULL;
        cancel_prompt(desktop);
    }
}

static bool paint_line(struct Desktop* desktop, struct Prompt* prompt) {
    // Scroll the command so the next key always has room. Use the actual
    // face advance bound instead of assuming a particular monospace font.
    if (!desktop->title_font)
        return false;
    size_t cells = prompt->width / ((desktop->title_font->size->metrics.max_advance >> 6) + 1);
    const char* start = prompt->line + prompt->length;
    while (cells-- && start > prompt->line) {
        --start;
        while (start > prompt->line && (*start & 0xc0) == 0x80)
            --start;
    }
    return label_buffer(desktop, prompt->text, start, 0xffffff, prompt->width, 32, CLIP_LABEL);
}

bool prompt_available(struct Desktop* desktop) {
    struct Output* output = desktop->current;
    struct Input* input = &desktop->input;
    if (!desktop->running || desktop->idle.locking || desktop->idle.parked ||
        desktop->idle.blanked || desktop->overview || desktop->region || desktop->prompt ||
        !output || !output->wlr || input->grab || input->grab_button ||
        input->seat->pointer_state.button_count || wlr_seat_pointer_has_grab(input->seat) ||
        wlr_seat_keyboard_has_grab(input->seat))
        return false;
    return true;
}

static bool prompt(struct Desktop* desktop, const char* label, void (*done)(void*, bool),
                   void* data, bool capture, bool review) {
    if (!prompt_available(desktop))
        return false;
    close_launcher(desktop);
    struct Output* output = desktop->current;
    struct Input* input = &desktop->input;
    int width = output->bounds.width - output->bounds.width / 4;
    if (width < 90 || output->bounds.height < 100)
        return false;
    struct Prompt* p = calloc(1, sizeof(*p));
    if (!p)
        return false;
    stop_transition(output);
    p->output = output;
    p->capture = capture;
    p->review = review;
    p->tree = wlr_scene_tree_create(&desktop->scene->tree);
    p->width = width - 32;
    p->done = done;
    p->data = data;
    const float base[] = {0.035f, 0.045f, 0.062f, 1};
    if (!p->tree || !wlr_scene_rect_create(p->tree, width, 92, base) ||
        !wlr_scene_rect_create(p->tree, width, 3, desktop->decor_theme.accent))
        goto fail;
    struct wlr_scene_buffer* title = wlr_scene_buffer_create(p->tree, NULL);
    p->text = wlr_scene_buffer_create(p->tree, NULL);
    if (!title || !p->text ||
        !label_buffer(desktop, title, label, 0xffffff, p->width, 32,
                      done ? REQUIRE_FULL_LABEL : CLIP_LABEL))
        goto fail;
    if (done) {
        if (!label_buffer(desktop, p->text,
                          review
                              ? (data ? "Alt+Y  Stop      Tab  Next      Esc  Back" : "Esc  Back")
                          : capture ? "Alt+Y  One frame      Alt+S  Stream      Esc  Deny"
                                    : "Alt+Y  Allow      Esc  Deny",
                          0xcdeaff, p->width, 32, REQUIRE_FULL_LABEL))
            goto fail;
    } else if (!(p->line = strdup("")))
        goto fail;
    wlr_scene_node_set_position(&title->node, 16, 10);
    wlr_scene_node_set_position(&p->text->node, 16, 46);
    wlr_scene_node_set_position(&p->tree->node,
                                output->root->node.x + (output->bounds.width - width) / 2,
                                output->root->node.y + (output->bounds.height - 92) / 4);
    desktop->prompt = p;
    finish_cycle(desktop);
    wlr_seat_keyboard_notify_clear_focus(input->seat);
    wlr_seat_pointer_notify_clear_focus(input->seat);
    return true;
fail:
    if (p->tree)
        wlr_scene_node_destroy(&p->tree->node);
    free(p);
    return false;
}

bool start_prompt(struct Desktop* desktop, const char* label, void (*done)(void*, bool),
                  void* data) {
    return prompt(desktop, label, done, data, false, false);
}

bool capture_prompt(struct Desktop* desktop, const char* label, void (*done)(void*, bool),
                    void* data) {
    return prompt(desktop, label, done, data, true, false);
}

bool review_prompt(struct Desktop* desktop, const char* label, void (*done)(void*, bool),
                   void* data) {
    return prompt(desktop, label, done, data, false, true);
}

// Never approve a request before the frame containing this very prompt
// has retired. Completion of the previous in-flight frame cannot arm it.
void prompt_submitted(struct Output* output) {
    struct Prompt* p = output->desktop->prompt;
    if (p && p->output == output)
        p->submitted = true;
}

void prompt_visible(struct Output* output) {
    struct Prompt* p = output->desktop->prompt;
    if (p && p->output == output && p->submitted)
        p->visible = true;
}

void prompt_key(struct Desktop* desktop, struct wlr_keyboard* device, uint32_t code) {
    struct Prompt* p = desktop->prompt;
    xkb_keysym_t key = xkb_state_key_get_one_sym(device->xkb_state, code + 8);
    if (key == XKB_KEY_Escape) {
        cancel_prompt(desktop);
        return;
    }
    if (p->visible && p->review && p->data && key == XKB_KEY_Tab) {
        desktop->review_next = true;
        close_prompt(desktop, false);
        desktop->review_next = false;
        return;
    }
    if (p->done) {
        const uint32_t mods = wlr_keyboard_get_modifiers(device);
        if (p->visible && p->data && (key == XKB_KEY_y || (p->capture && key == XKB_KEY_s)) &&
            (mods & (WLR_MODIFIER_LOGO | WLR_MODIFIER_ALT | WLR_MODIFIER_CTRL |
                     WLR_MODIFIER_SHIFT)) == WLR_MODIFIER_ALT) {
            desktop->allow_stream = key == XKB_KEY_s;
            close_prompt(desktop, true);
            desktop->allow_stream = false;
        }
        return;
    }
    if (key == XKB_KEY_Return || key == XKB_KEY_KP_Enter) {
        close_prompt(desktop, true);
        return;
    }
    if (key == XKB_KEY_BackSpace) {
        while (p->length && (p->line[--p->length] & 0xc0) == 0x80) {
        }
        p->line[p->length] = 0;
    } else {
        char utf8[8];
        int n = xkb_state_key_get_utf8(device->xkb_state, code + 8, utf8, sizeof(utf8));
        if (n <= 0 || n >= (int)sizeof(utf8) || (unsigned char)*utf8 < 32 ||
            p->length > SIZE_MAX - n - 1)
            return;
        char* next = realloc(p->line, p->length + n + 1);
        if (!next)
            return;
        p->line = next;
        memcpy(p->line + p->length, utf8, n + 1);
        p->length += n;
    }
    if (!paint_line(desktop, p))
        cancel_prompt(desktop);
}

struct Action {
    struct wl_resource* resource;
    struct Desktop* desktop;
    struct wl_listener unmap;
    struct wl_list link;
    bool active;
    char name[];
};

static void drop_action(struct Action* a) {
    wl_resource_set_user_data(a->resource, NULL);
    wl_list_remove(&a->unmap.link);
    wl_list_remove(&a->link);
    free(a);
}

static void decision(void* data, bool approved) {
    struct Action* a = data;
    tvvt_action_v1_send_state(a->resource, approved);
    if (approved)
        a->active = true;
    else
        drop_action(a);
}

static void revoke(struct Action* a) {
    if (a->active)
        decision(a, false);
    else
        cancel_prompt(a->desktop);
}

void revoke_actions(struct Desktop* desktop) {
    struct Action *a, *tmp;
    wl_list_for_each_safe(a, tmp, &desktop->actions, link) revoke(a);
}

static void unmap(struct wl_listener* listener, void* data) {
    (void)data;
    struct Action* a = wl_container_of(listener, a, unmap);
    revoke(a);
}

static void release(struct wl_resource* resource) {
    struct Action* a = wl_resource_get_user_data(resource);
    if (!a)
        return;
    if (!a->active) {
        a->desktop->prompt->done = NULL;
        cancel_prompt(a->desktop);
    }
    drop_action(a);
}

static void destroy(struct wl_client* client, struct wl_resource* resource) {
    (void)client;
    wl_resource_destroy(resource);
}

static struct Action* find(struct Desktop* desktop, const char* name) {
    struct Action* a;
    wl_list_for_each(a, &desktop->actions, link) if (!strcmp(name, a->name)) return a;
    return NULL;
}

void notify_action(struct Desktop* desktop, const char* name) {
    struct Action* a = find(desktop, name);
    if (a && a->active)
        tvvt_action_v1_send_activated(a->resource);
}

static void request(struct wl_client* client, struct wl_resource* manager, uint32_t id,
                    struct wl_resource* origin, uint32_t serial, const char* name) {
    static const struct tvvt_action_v1_interface methods = {.destroy = destroy};
    struct Desktop* desktop = wl_resource_get_user_data(manager);
    struct wlr_seat_keyboard_state* state = &desktop->input.seat->keyboard_state;
    struct wlr_surface* surface = wlr_surface_from_resource(origin);
    struct wl_resource* resource = wl_resource_create(client, &tvvt_action_v1_interface, 1, id);
    if (!resource) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(resource, &methods, NULL, release);
    if (!surface || !surface->mapped || state->focused_surface != surface ||
        !wlr_seat_client_validate_event_serial(state->focused_client, serial) ||
        !action_configured(desktop, name) || find(desktop, name)) {
        tvvt_action_v1_send_state(resource, false);
        return;
    }
    struct Action* a = calloc(1, sizeof(*a) + strlen(name) + 1);
    if (!a) {
        wl_client_post_no_memory(client);
        return;
    }
    pid_t pid;
    wl_client_get_credentials(client, &pid, NULL, NULL);
    char* label = NULL;
    if (asprintf(&label, "Allow process %d to receive desktop action %s?", pid, name) < 0 ||
        !start_prompt(desktop, label, decision, a)) {
        free(a);
        tvvt_action_v1_send_state(resource, false);
    } else {
        a->resource = resource;
        a->desktop = desktop;
        strcpy(a->name, name);
        wl_resource_set_user_data(resource, a);
        subscribe(&surface->events.unmap, &a->unmap, unmap);
        wl_list_insert(&desktop->actions, &a->link);
    }
    free(label);
}

static void bind_manager(struct wl_client* client, void* data, uint32_t version, uint32_t id) {
    static const struct tvvt_action_manager_v1_interface methods = {
        .destroy = destroy,
        .subscribe = request,
    };
    struct wl_resource* resource =
        wl_resource_create(client, &tvvt_action_manager_v1_interface, version, id);
    if (resource)
        wl_resource_set_implementation(resource, &methods, data, NULL);
    else
        wl_client_post_no_memory(client);
}

bool register_actions(struct Desktop* desktop) {
    return wl_global_create(desktop->display, &tvvt_action_manager_v1_interface, 1, desktop,
                            bind_manager);
}
