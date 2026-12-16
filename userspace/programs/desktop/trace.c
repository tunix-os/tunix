#include "desktop.h"

uint64_t clock_sample(clockid_t clock) {
    struct timespec now;
    if (clock_gettime(clock, &now))
        return 0;
    return (uint64_t)now.tv_sec * 1000000000 + now.tv_nsec;
}

uint64_t probe_clock(void) {
    return clock_sample(CLOCK_MONOTONIC);
}

void flush_key_batch(void *opaque) {
    struct Desktop *desktop = opaque;
    if (desktop->key_flush_client) {
        const uint64_t flushing = probe_clock();
        wl_client_flush(desktop->key_flush_client);
        for (size_t i = desktop->key_batch_start; i < desktop->key_count; ++i)
            desktop->key_forwards[i].flushing = flushing;
        desktop->key_flush_client = NULL;
    }
    desktop->key_batch_start = desktop->key_count;
}

void probe_key(struct Desktop *desktop, uint32_t time) {
    struct FrameProbe *probe = &desktop->probe;
    struct View *view = desktop->input.focus;
    const char *id = view ? view->toplevel->app_id : NULL;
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
        void *grown = realloc(probe->rows, probe->capacity * 2 * sizeof(*probe->rows));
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

void probe_commit(struct wl_listener *listener, void *data) {
    (void)data;
    struct View *view = wl_container_of(listener, view, trace_commit);
    struct FrameProbe *probe = &view->desktop->probe;
    if (probe->target == view && !probe->pending.commit)
        probe->pending.commit = probe_clock();
}

bool init_probe(struct FrameProbe *probe, const char *count) {
    if (!count)
        return true;
    char *end;
    unsigned long capacity = strtoul(count, &end, 10);
    if (!capacity || *end || capacity > SIZE_MAX / sizeof(*probe->rows))
        return false;
    probe->capacity = capacity;
    probe->rows = calloc(capacity, sizeof(*probe->rows));
    return probe->rows != NULL;
}

void finish_probe(struct FrameProbe *probe) {
    for (size_t i = 0; i < probe->count; ++i) {
        const struct InputFrame *r = &probe->rows[i];
        fprintf(stdout, "W9FRAME %s %u %u %llu %llu %llu %llu %llu %llu %llu\n", r->client,
                r->sequence, r->input_ms, (unsigned long long)r->dispatch,
                (unsigned long long)r->commit, (unsigned long long)r->uploaded,
                (unsigned long long)r->output.paint, (unsigned long long)r->output.present,
                (unsigned long long)r->output.exported, (unsigned long long)r->output.retired);
    }
    free(probe->rows);
}
