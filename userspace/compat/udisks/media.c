// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "bridge.h"
#include <errno.h>
#include <string.h>

// The broker selects a panel for the authenticated UID, never a PID to act
// upon. Even a client that registers itself and fakes Complete has no ticket.
// Success requires a matching, restricted attachment in our own namespace.
typedef struct {
    GDBusMethodInvocation* call;
    guint64 id, serial, attachment, revision;
    guint uid, timeout, watch;
    gboolean writable, unmount;
} Request;

typedef struct {
    char* name;
    guint uid, watch;
    Request* request;
} Agent;

static GHashTable* agents;
static guint64 sequence;

static void fail(GDBusMethodInvocation* call, const char* type, const char* message) {
    g_dbus_method_invocation_return_dbus_error(call, type, message);
}

static void dispose(Request* r) {
    if (r->timeout)
        g_source_remove(r->timeout);
    if (r->watch)
        g_bus_unwatch_name(r->watch);
    g_object_unref(r->call);
    g_free(r);
}

static void cancel(Agent* a, const char* message) {
    Request* r = a->request;
    if (!r)
        return;
    a->request = NULL;
    g_dbus_connection_emit_signal(g_dbus_method_invocation_get_connection(r->call), a->name,
                                  MANAGER, AGENT, "Cancel", g_variant_new("(t)", r->serial), NULL);
    fail(r->call, FAILURE "Cancelled", message);
    dispose(r);
}

static gboolean expired(gpointer data) {
    Agent* a = data;
    a->request->timeout = 0;
    cancel(a, "Confirmation expired. Inspect MountPoints before retrying.");
    return G_SOURCE_REMOVE;
}

static void caller_lost(GDBusConnection* bus, const char* name, gpointer data) {
    (void)bus;
    (void)name;
    cancel(data, "Requesting application closed");
}

static void retire(gpointer data) {
    Agent* a = data;
    cancel(a, "Desktop unavailable");
    g_bus_unwatch_name(a->watch);
    g_free(a->name);
    g_free(a);
}

static void agent_lost(GDBusConnection* bus, const char* name, gpointer data) {
    (void)bus;
    (void)data;
    g_hash_table_remove(agents, name);
}

void media_removed(guint64 id) {
    GHashTableIter it;
    gpointer value;
    g_hash_table_iter_init(&it, agents);
    while (g_hash_table_iter_next(&it, NULL, &value)) {
        Agent* a = value;
        if (a->request && a->request->id == id)
            cancel(a, "Partition retired");
    }
}

static GArray* inspect(Request* r) {
    Record part;
    if (tunix_device_lookup(r->id, &part) || part.kind != TU_DEV_PARTITION ||
        (r->revision && part.revision != r->revision) || part.transport != TU_DISK_USB ||
        !(part.flags & TU_DEV_F_READY) ||
        (part.flags & (TU_DEV_F_FAULT | TU_DEV_F_BUSY | TU_DEV_F_REMOVING)) ||
        !*filesystem(&part) || (r->writable && !(part.flags & TU_DEV_F_WRITABLE)))
        return NULL;
    g_autofree char* name =
        g_strdup_printf("disk%" G_GUINT64_FORMAT "p%u", part.source - 1, part.unit);
    return mounts_for(name);
}

static char* target(Request* r) {
    return g_strdup_printf("/run/media/%u/%" G_GUINT64_FORMAT, r->uid, r->id);
}

static gboolean confirm(Agent* a, Request* r) {
    if (a->request || sequence == G_MAXUINT64) {
        fail(r->call, FAILURE "DeviceBusy", "An approval is already pending");
        return FALSE;
    }
    g_autoptr(GArray) state = inspect(r);
    if (!state) {
        fail(r->call, FAILURE "NotSupported", "Expected a ready USB filesystem");
        return FALSE;
    }
    if (r->unmount) {
        g_autofree char* path = target(r);
        if (state->len != 1 || strcmp(g_array_index(state, Mount, 0).target, path)) {
            fail(r->call, FAILURE "NotMountedByUser", "Expected one personal mount");
            return FALSE;
        }
        // Ordinary UDisks clients select today's attachment. A native GMount
        // supplies its observed ID so a stale view cannot detach a remount.
        guint64 current = g_array_index(state, Mount, 0).attachment;
        if (r->attachment && r->attachment != current) {
            fail(r->call, FAILURE "Stale", "Attachment was replaced");
            return FALSE;
        }
        r->attachment = current;
    } else if (state->len) {
        fail(r->call, FAILURE "AlreadyMounted", "The volume is already in use");
        return FALSE;
    }
    r->serial = ++sequence;
    GDBusConnection* bus = g_dbus_method_invocation_get_connection(r->call);
    const char* operation = r->unmount ? "unmount" : r->writable ? "rw" : "ro";
    GVariant* args = g_variant_new("(ttst)", r->serial, r->id, operation, r->attachment);
    if (!g_dbus_connection_emit_signal(bus, a->name, MANAGER, AGENT, "Confirm", args, NULL)) {
        fail(r->call, FAILURE "Failed", "Desktop disconnected");
        return FALSE;
    }
    a->request = r;
    r->watch =
        g_bus_watch_name_on_connection(bus, g_dbus_method_invocation_get_sender(r->call),
                                       G_BUS_NAME_WATCHER_FLAGS_NONE, NULL, caller_lost, a, NULL);
    // Remain within the conventional 25-second client call timeout. A
    // timeout cancels an open prompt, never retries a submitted mutation.
    r->timeout = g_timeout_add(23000, expired, a);
    return TRUE;
}

static void report(Request* r, guint error) {
    if (error) {
        const char* type = error == ECANCELED                  ? FAILURE "NotAuthorizedDismissed"
                           : error == EPERM || error == EACCES ? FAILURE "NotAuthorized"
                           : error == EBUSY                    ? FAILURE "DeviceBusy"
                                                               : FAILURE "Failed";
        fail(r->call, type, error <= G_MAXINT ? g_strerror(error) : "Invalid response");
        return;
    }
    g_autoptr(GArray) state = inspect(r);
    if (state && r->unmount && !state->len) {
        g_dbus_method_invocation_return_value(r->call, NULL);
        return;
    }
    if (state && !r->unmount && state->len == 1) {
        g_autofree char* path = target(r);
        const Mount* mount = &g_array_index(state, Mount, 0);
        guint required =
            TU_MOUNT_NOSUID | TU_MOUNT_NODEV | TU_MOUNT_NOEXEC | (r->writable ? 0 : TU_MOUNT_RO);
        if (!strcmp(path, mount->target) && (mount->options & TU_MOUNT_OPTIONS) == required) {
            g_dbus_method_invocation_return_value(r->call, g_variant_new("(s)", path));
            return;
        }
    }
    fail(r->call, FAILURE "Failed", "Mount state changed or unavailable");
}

static gboolean complete(TuMedia* media, GDBusMethodInvocation* call, guint64 serial, guint error,
                         gpointer data) {
    (void)data;
    Agent* a = g_hash_table_lookup(agents, g_dbus_method_invocation_get_sender(call));
    if (!a || !a->request || a->request->serial != serial) {
        fail(call, FAILURE "NotAuthorized", "No matching request");
        return TRUE;
    }
    Request* r = a->request;
    a->request = NULL;
    report(r, error);
    dispose(r);
    tu_media_complete_complete(media, call);
    return TRUE;
}

// Only a human-control operation or registration needs a credential query.
// The daemon stays responsive to discovery and disconnects while it runs.
static void identity(GObject* source, GAsyncResult* result, gpointer data) {
    Request* r = data;
    GDBusConnection* bus = G_DBUS_CONNECTION(source);
    g_autoptr(GVariant) response = g_dbus_connection_call_finish(bus, result, NULL);
    const char* name = g_dbus_method_invocation_get_sender(r->call);
    if (!response) {
        fail(r->call, FAILURE "NotAuthorized", "Unknown connection owner");
        dispose(r);
        return;
    }
    g_variant_get(response, "(u)", &r->uid);
    Agent* a = g_hash_table_lookup(agents, name);
    if (!r->id) {
        if (!a) {
            a = g_new0(Agent, 1);
            a->name = g_strdup(name);
            a->uid = r->uid;
            a->watch = g_bus_watch_name_on_connection(bus, name, G_BUS_NAME_WATCHER_FLAGS_NONE,
                                                      NULL, agent_lost, NULL, NULL);
            g_hash_table_insert(agents, a->name, a);
        }
        g_dbus_method_invocation_return_value(r->call, NULL);
        dispose(r);
        return;
    }
    if (!a) {
        GHashTableIter it;
        gpointer value;
        g_hash_table_iter_init(&it, agents);
        while (g_hash_table_iter_next(&it, NULL, &value)) {
            Agent* candidate = value;
            if (candidate->uid != r->uid)
                continue;
            if (a) {
                fail(r->call, FAILURE "NotAuthorized", "Choose a desktop's own media control");
                dispose(r);
                return;
            }
            a = candidate;
        }
    }
    if (!a || a->uid != r->uid)
        fail(r->call, FAILURE "NotAuthorized", "No same-user desktop agent");
    else if (confirm(a, r))
        return;
    dispose(r);
}

static gboolean route(GDBusMethodInvocation* call, guint64 id, gboolean unmount, gboolean write,
                      guint64 revision, guint64 attachment) {
    Request* r = g_new0(Request, 1);
    r->id = id;
    r->unmount = unmount;
    r->writable = write;
    r->revision = revision;
    r->attachment = attachment;
    r->call = g_object_ref(call);
    g_dbus_connection_call(g_dbus_method_invocation_get_connection(call), "org.freedesktop.DBus",
                           "/org/freedesktop/DBus", "org.freedesktop.DBus", "GetConnectionUnixUser",
                           g_variant_new("(s)", g_dbus_method_invocation_get_sender(call)),
                           G_VARIANT_TYPE("(u)"), G_DBUS_CALL_FLAGS_NONE, -1, NULL, identity, r);
    return TRUE;
}

static gboolean registration(TuMedia* media, GDBusMethodInvocation* call, gpointer data) {
    (void)media;
    (void)data;
    return route(call, 0, FALSE, FALSE, 0, 0);
}

static gboolean request(TuFilesystem* fs, GDBusMethodInvocation* call, GVariant* options,
                        gpointer data) {
    (void)fs;
    const guint64 id = (guintptr)data;
    const gboolean unmount = !strcmp(g_dbus_method_invocation_get_method_name(call), "Unmount");
    gboolean write = FALSE, mode = FALSE;
    guint64 revision = 0, attachment = 0;
    // No opaque option passthrough to the native mount API.
    GVariantIter it;
    g_variant_iter_init(&it, options);
    const char* key;
    GVariant* value;
    while (g_variant_iter_next(&it, "{&sv}", &key, &value)) {
        gboolean valid = FALSE;
        if (!strcmp(key, "auth.no_user_interaction") &&
            g_variant_is_of_type(value, G_VARIANT_TYPE_BOOLEAN))
            valid = !g_variant_get_boolean(value);
        if (!unmount && !mode && !strcmp(key, "options") &&
            g_variant_is_of_type(value, G_VARIANT_TYPE_STRING)) {
            const char* arg = g_variant_get_string(value, NULL);
            write = !strcmp(arg, "rw");
            mode = TRUE;
            valid = write || !strcmp(arg, "ro") || !*arg;
        }
        if (!revision && !strcmp(key, "tunix.revision") &&
            g_variant_is_of_type(value, G_VARIANT_TYPE_UINT64)) {
            revision = g_variant_get_uint64(value);
            valid = revision != 0;
        }
        if (unmount && !attachment && !strcmp(key, "tunix.attachment") &&
            g_variant_is_of_type(value, G_VARIANT_TYPE_UINT64)) {
            attachment = g_variant_get_uint64(value);
            valid = attachment != 0;
        }
        g_variant_unref(value);
        if (!valid) {
            fail(call, FAILURE "NotSupported", "Interactive approval and ro or rw required");
            return TRUE;
        }
    }
    return route(call, id, unmount, write, revision, attachment);
}

void media_init(TuMedia* media) {
    agents = g_hash_table_new_full(g_str_hash, g_str_equal, NULL, retire);
    g_signal_connect(media, "handle-register", G_CALLBACK(registration), NULL);
    g_signal_connect(media, "handle-complete", G_CALLBACK(complete), NULL);
}

void media_bind(TuFilesystem* fs, guint64 id) {
    g_signal_connect(fs, "handle-mount", G_CALLBACK(request), (gpointer)(guintptr)id);
    g_signal_connect(fs, "handle-unmount", G_CALLBACK(request), (gpointer)(guintptr)id);
}
