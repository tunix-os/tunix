// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

// Keep privileged operations out of the monitor. Only the active compositor
// can redeem a ticket after the user approves a brokered media request.
#include "volumes.h"

#define UDISKS "org.freedesktop.UDisks2"
#define BLOCKS "/org/freedesktop/UDisks2/block_devices/tunix_"

static void fail_request(GTask* task, GError* error) {
    g_autofree char* name = g_dbus_error_get_remote_error(error);
    if (!name) {
        g_task_return_error(task, error);
        return;
    }
    GIOErrorEnum code = G_IO_ERROR_FAILED;
    if (g_str_has_suffix(name, ".NotAuthorizedDismissed") || g_str_has_suffix(name, ".Cancelled"))
        code = G_IO_ERROR_CANCELLED;
    else if (g_str_has_suffix(name, ".NotAuthorized") ||
             g_str_has_suffix(name, ".NotMountedByUser"))
        code = G_IO_ERROR_PERMISSION_DENIED;
    else if (g_str_has_suffix(name, ".DeviceBusy"))
        code = G_IO_ERROR_BUSY;
    else if (g_str_has_suffix(name, ".AlreadyMounted"))
        code = G_IO_ERROR_ALREADY_MOUNTED;
    else if (g_str_has_suffix(name, ".NotSupported"))
        code = G_IO_ERROR_NOT_SUPPORTED;
    else if (g_str_has_suffix(name, ".UnknownObject") || g_str_has_suffix(name, ".Stale"))
        code = G_IO_ERROR_NOT_FOUND;
    g_dbus_error_strip_remote_error(error);
    g_task_return_new_error(task, G_IO_ERROR, code, "%s", error->message);
    g_error_free(error);
}

static void completed(GObject* source, GAsyncResult* result, gpointer data) {
    g_autoptr(GTask) task = data;
    TuItem* item = g_task_get_source_object(task);
    TuMonitor* monitor = g_task_get_task_data(task);
    GError* error = NULL;
    GDBusConnection* bus = G_DBUS_CONNECTION(source);
    g_autoptr(GVariant) reply = g_dbus_connection_call_finish(bus, result, &error);
    // A private sender per human operation makes cancellation observable
    // as caller loss. Never repeat a request after a timeout or disconnect.
    g_dbus_connection_close(bus, NULL, NULL, NULL);
    if (!reply) {
        fail_request(task, error);
        return;
    }

    // A different namespace can observe different attachments. Report
    // success only after reconciling the caller's own view.
    gboolean visible = FALSE;
    if (monitor_refresh(monitor)) {
        if (item->kind == MOUNT)
            visible = !item_current(item);
        else {
            const char* target;
            g_variant_get(reply, "(&s)", &target);
            g_autoptr(GMount) mount = g_volume_get_mount(G_VOLUME(item));
            if (mount) {
                g_autoptr(GFile) root = g_mount_get_root(mount);
                g_autofree char* path = g_file_get_path(root);
                visible = !g_strcmp0(path, target);
            }
        }
    }
    if (visible)
        g_task_return_boolean(task, TRUE);
    else
        g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_FAILED,
                                "Media operation completed outside the current view");
}

static void connected(GObject* source, GAsyncResult* result, gpointer data) {
    (void)source;
    g_autoptr(GTask) task = data;
    TuItem* item = g_task_get_source_object(task);
    GError* error = NULL;
    g_autoptr(GDBusConnection) bus = g_dbus_connection_new_for_address_finish(result, &error);
    if (!bus) {
        fail_request(task, error);
        return;
    }
    if (g_task_return_error_if_cancelled(task))
        return;
    if (!item_current(item)) {
        g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_NOT_FOUND, "Volume retired");
        return;
    }

    gboolean unmount = item->kind == MOUNT;
    TuItem* volume = unmount ? item->parent : item;
    g_autofree char* object = g_strdup_printf(BLOCKS "%" G_GUINT64_FORMAT, volume->id);
    GVariantBuilder options;
    g_variant_builder_init(&options, G_VARIANT_TYPE_VARDICT);
    if (volume->revision)
        g_variant_builder_add(&options, "{sv}", "tunix.revision",
                              g_variant_new_uint64(volume->revision));
    if (unmount)
        g_variant_builder_add(&options, "{sv}", "tunix.attachment", g_variant_new_uint64(item->id));
    else
        g_variant_builder_add(&options, "{sv}", "options",
                              g_variant_new_string(volume->writable ? "rw" : "ro"));
    g_dbus_connection_call(bus, UDISKS, object, UDISKS ".Filesystem", unmount ? "Unmount" : "Mount",
                           g_variant_new("(a{sv})", &options),
                           unmount ? G_VARIANT_TYPE_UNIT : G_VARIANT_TYPE("(s)"),
                           G_DBUS_CALL_FLAGS_NO_AUTO_START, -1, g_task_get_cancellable(task),
                           completed, g_object_ref(task));
}

void media_begin(TuItem* item, guint flags, GCancellable* cancel, GAsyncReadyCallback done,
                 gpointer data) {
    g_autoptr(GTask) task = g_task_new(item, cancel, done, data);
    if (g_task_return_error_if_cancelled(task))
        return;
    TuMonitor* owner = g_weak_ref_get(&item->monitor);
    g_task_set_task_data(task, owner, owner ? g_object_unref : NULL);
    gboolean allowed = item->kind == MOUNT ? g_mount_can_unmount(G_MOUNT(item))
                                           : g_volume_can_mount(G_VOLUME(item));
    if (!owner || !allowed || flags) {
        g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED,
                                "Expected an available personal USB volume and no force flags");
        return;
    }
    GError* error = NULL;
    g_autofree char* address = g_dbus_address_get_for_bus_sync(G_BUS_TYPE_SYSTEM, cancel, &error);
    if (!address) {
        fail_request(task, error);
        return;
    }
    // The GVolumeMonitor contract puts calls on the default main context.
    // Cancellation before dispatch is definitive. A confirmed result wins
    // over a later cancellation racing delivery of the callback.
    g_task_set_check_cancellable(task, FALSE);
    g_dbus_connection_new_for_address(address,
                                      G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT |
                                          G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION,
                                      NULL, cancel, connected, g_object_ref(task));
}
