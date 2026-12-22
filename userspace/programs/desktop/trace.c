// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "desktop.h"
#include <tunix/process_info.h>

uint64_t clock_sample(clockid_t clock) {
    struct timespec now;
    if (clock_gettime(clock, &now))
        return 0;
    return (uint64_t)now.tv_sec * 1000000000 + now.tv_nsec;
}

uint64_t probe_clock(void) {
    return clock_sample(CLOCK_MONOTONIC);
}

void flush_key_batch(void* opaque) {
    struct Desktop* desktop = opaque;
    if (desktop->key_flush_client) {
        const uint64_t flushing = probe_clock();
        wl_client_flush(desktop->key_flush_client);
        for (size_t i = desktop->key_batch_start; i < desktop->key_count; ++i)
            desktop->key_forwards[i].flushing = flushing;
        desktop->key_flush_client = NULL;
    }
    desktop->key_batch_start = desktop->key_count;
}

void probe_key(struct Desktop* desktop, uint32_t time) {
    struct FrameProbe* probe = &desktop->probe;
    struct View* view = desktop->input.focus;
    const char* id = view ? view->toplevel->app_id : NULL;
    const char prefix[] = "org.tunix.W9.gui-";
    // The benchmark client in a terminal has no Wayland objects. Only
    // trace the compositor's own background terminal. Join the response
    // with the client's PTY read timestamp after the run.
    if (view && view->background)
        id = "tty";
    else if (!id || strncmp(id, prefix, sizeof(prefix) - 1) ||
             strlen(id) >= sizeof(probe->pending.client))
        return;
    // Shell commands share this terminal and can also contain the probe
    // key. Preserve those observations for disambiguation without imposing
    // a ceiling on the number of incidental commits.
    if (probe->count + (probe->awaiting != NULL) >= probe->capacity) {
        if (probe->capacity > SIZE_MAX / sizeof(*probe->rows) / 2)
            return;
        void* grown = realloc(probe->rows, probe->capacity * 2 * sizeof(*probe->rows));
        if (!grown)
            return;
        probe->rows = grown;
        probe->capacity *= 2;
    }
    probe->pending = (struct InputFrame){
        .sequence = ++view->trace_sequence,
        .input_ms = time,
        .dispatch = probe_clock(),
    };
    strcpy(probe->pending.client, id);
    probe->target = view;
}

void probe_commit(struct wl_listener* listener, void* data) {
    (void)data;
    struct View* view = wl_container_of(listener, view, trace_commit);
    struct FrameProbe* probe = &view->desktop->probe;
    if (probe->target == view && !probe->pending.commit)
        probe->pending.commit = probe_clock();
}

bool init_probe(struct FrameProbe* probe, const char* count) {
    if (!count)
        return true;
    char* end;
    unsigned long capacity = strtoul(count, &end, 10);
    if (!capacity || *end || capacity > SIZE_MAX / sizeof(*probe->rows))
        return false;
    probe->capacity = capacity;
    probe->rows = calloc(capacity, sizeof(*probe->rows));
    return probe->rows != NULL;
}

void finish_probe(struct FrameProbe* probe) {
    for (size_t i = 0; i < probe->count; ++i) {
        const struct InputFrame* r = &probe->rows[i];
        fprintf(stdout, "W9FRAME %s %u %u %llu %llu %llu %llu %llu %llu %llu\n", r->client,
                r->sequence, r->input_ms, (unsigned long long)r->dispatch,
                (unsigned long long)r->commit, (unsigned long long)r->uploaded,
                (unsigned long long)r->output.paint, (unsigned long long)r->output.present,
                (unsigned long long)r->output.exported, (unsigned long long)r->output.retired);
    }
    free(probe->rows);
}

// Compare panels without tracing normal rendering. Sample the same child twice
// outside the measured input workload, before asking the host to inject keys.
struct PanelProbe {
    struct wl_event_source* timer;
    int seconds;
    uint64_t start, registry, layer, mapped, commits;
    struct tunix_process_info_v2 first;
};

void probe_panel_stop(struct Desktop* desktop) {
    struct PanelProbe* probe = desktop->panel_probe;
    if (probe) {
        wl_event_source_remove(probe->timer);
        free(probe);
        desktop->panel_probe = NULL;
    }
}

static int sample_panel(void* data) {
    struct Desktop* desktop = data;
    struct PanelProbe* probe = desktop->panel_probe;
    const unsigned required = TU_PROCESS_CPU_VALID | TU_PROCESS_RSS_VALID;
    struct tunix_process_query_v2 query = {
        .version = TU_PROCESS_INFO_VERSION_2,
        .bytes = sizeof(query),
        .pid = desktop->panel_child.pid,
    };
    const struct tunix_process_info_v2* now = query.records;
    const struct tunix_process_info_v2* first = &probe->first;
    if (query.pid <= 0 || tunix_process_query_v2(&query) || query.count != 1)
        goto failed;
    if ((now->base.valid & required) != required) {
        // Process-accounting contention is observable. Retry asynchronously
        // without blocking Wayland dispatch or recording invalid zeroes.
        const uint64_t due = first->base.incarnation
                                 ? first->base.sampled_ns + probe->seconds * 1000000000ULL
                                 : probe->mapped;
        if (probe_clock() < due + 10000000000ULL && !wl_event_source_timer_update(probe->timer, 10))
            return 0;
        goto failed;
    }
    if (!first->base.incarnation) {
        probe->first = *now;
        probe->commits = desktop->panel_commits;
        if (!wl_event_source_timer_update(probe->timer, 1000 * probe->seconds))
            return 0;
        goto failed;
    }
    if (first->base.incarnation != now->base.incarnation ||
        first->base.image_epoch != now->base.image_epoch ||
        now->base.sampled_ns <= first->base.sampled_ns || now->user_ns < first->user_ns ||
        now->kernel_ns < first->kernel_ns)
        goto failed;
    if (probe->registry < probe->start || probe->layer < probe->registry ||
        probe->mapped < probe->layer)
        goto failed;
    fprintf(stderr,
            "WCPANEL first_map_ns=%llu elapsed_ns=%llu user_ns=%llu kernel_ns=%llu "
            "commits=%llu rss_bytes=%llu threads=%u window_s=%d initial_rss_bytes=%llu "
            "registry_ns=%llu layer_ns=%llu initial_user_ns=%llu initial_kernel_ns=%llu pid=%d\n",
            (unsigned long long)(probe->mapped - probe->start),
            (unsigned long long)(now->base.sampled_ns - first->base.sampled_ns),
            (unsigned long long)(now->user_ns - first->user_ns),
            (unsigned long long)(now->kernel_ns - first->kernel_ns),
            (unsigned long long)(desktop->panel_commits - probe->commits),
            (unsigned long long)now->resident_bytes, now->base.threads, probe->seconds,
            (unsigned long long)first->resident_bytes,
            (unsigned long long)(probe->registry - probe->start),
            (unsigned long long)(probe->layer - probe->start), (unsigned long long)first->user_ns,
            (unsigned long long)first->kernel_ns, desktop->panel_child.pid);
    probe_panel_stop(desktop);
    return 0;
failed:
    fputs("WCPANEL unavailable\n", stderr);
    probe_panel_stop(desktop);
    return 0;
}

void probe_panel_start(struct Desktop* desktop) {
    probe_panel_stop(desktop);
    if (!getenv("TUNIX_PANEL_PROFILE"))
        return;
    // The ordinary comparison is short. Select a longer observation for
    // less frequent work such as storage, network and clock updates.
    const char* window = getenv("TUNIX_PANEL_IDLE_S");
    char* end;
    long seconds = window ? strtol(window, &end, 10) : 4;
    if ((window && *end) || seconds <= 0 || seconds > INT_MAX / 1000) {
        fputs("WCPANEL invalid idle window\n", stderr);
        return;
    }
    struct PanelProbe* probe = calloc(1, sizeof(*probe));
    if (!probe)
        return;
    probe->seconds = (int)seconds;
    probe->timer =
        wl_event_loop_add_timer(wl_display_get_event_loop(desktop->display), sample_panel, desktop);
    if (!probe->timer) {
        free(probe);
        return;
    }
    desktop->panel_probe = probe;
    probe->start = probe_clock();
}

// First milestones across all panel outputs. The event loop serializes
// these stamps with launch and map. Never delay the panel with an RPC.
void probe_panel_registry(struct PanelProbe* probe) {
    if (!probe->registry)
        probe->registry = probe_clock();
}

void probe_panel_layer(struct PanelProbe* probe) {
    if (!probe->layer)
        probe->layer = probe_clock();
}

void probe_panel_map(struct Desktop* desktop) {
    struct PanelProbe* probe = desktop->panel_probe;
    if (!probe)
        return;
    probe->mapped = probe_clock();
    // Exclude initial layout, font discovery and panel startup traffic.
    if (wl_event_source_timer_update(probe->timer, 1000))
        probe_panel_stop(desktop);
}
