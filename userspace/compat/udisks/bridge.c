// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

// Unprivileged ObjectManager projection. Neither a device ID nor a sender
// name grants access to the hardware. Keep all object mutations on this loop.
#include "bridge.h"
#include <errno.h>
#include <fcntl.h>
#include <glib-unix.h>
#include <grp.h>
#include <pwd.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <tunix/internal/system_account.h>

typedef struct {
    guint64 id;
    TuObjectSkeleton *object, *drive;
    gboolean seen;
} Device;

static GDBusObjectManagerServer* server;
static GHashTable* devices;

const char* filesystem(const Record* r) {
    switch (r->filesystem) {
    case TU_DEV_FS_EXT2:
        return "ext2";
    case TU_DEV_FS_EXT4:
        return "ext4";
    case TU_DEV_FS_FAT32:
        return "vfat";
    default:
        return "";
    }
}

static const char* transport(const Record* r) {
    switch (r->transport) {
    case TU_DISK_USB:
        return "usb";
    case TU_DISK_AHCI:
        return "ata";
    case TU_DISK_NVME:
        return "nvme";
    default:
        return "";
    }
}

static const char* kind(const Record* r) {
    switch (r->kind) {
    case TU_DEV_USB:
        return "usb";
    case TU_DEV_PCI:
        return "pci";
    case TU_DEV_INPUT:
        return "input";
    case TU_DEV_DISK:
        return "disk";
    case TU_DEV_PARTITION:
        return "partition";
    default:
        return "unknown";
    }
}

static char* path(const char* group, guint64 id) {
    return g_strdup_printf(ROOT "/%s/tunix_%" G_GUINT64_FORMAT, group, id);
}

static const char* object_path(TuObjectSkeleton* object) {
    return g_dbus_object_get_object_path(G_DBUS_OBJECT(object));
}

static void retire(gpointer data) {
    Device* d = data;
    media_removed(d->id);
    g_dbus_object_manager_server_unexport(server, object_path(d->object));
    if (d->drive) {
        g_dbus_object_manager_server_unexport(server, object_path(d->drive));
        g_object_unref(d->drive);
    }
    g_object_unref(d->object);
    g_free(d);
}

// Refresh all visible aliases together. A point lookup for every device
// would multiply the kernel's namespace snapshot work by the disk count.
GArray* mounts_for(const char* source) {
    struct tunix_mount_request request = {
        .version = TU_MOUNT_VERSION,
        .bytes = sizeof request,
        .operation = TU_MOUNT_SNAPSHOT,
        .handle = -1,
    };
    int fd = tunix_mount_control(&request);
    if (fd < 0)
        return NULL;
    GArray* matches = g_array_new(FALSE, FALSE, sizeof(Mount));
    GHashTable* by_device =
        g_hash_table_new_full(g_str_hash, g_str_equal, g_free, (GDestroyNotify)g_ptr_array_unref);
    Mount row;
    for (;;) {
        ssize_t size = read(fd, &row, sizeof row);
        if (size < 0 && errno == EINTR)
            continue;
        if (size == 0)
            break;
        if (size != sizeof row) {
            close(fd);
            g_hash_table_unref(by_device);
            g_array_unref(matches);
            return NULL;
        }
        if (source && !strcmp(row.source, source))
            g_array_append_val(matches, row);
        GPtrArray* paths = g_hash_table_lookup(by_device, row.source);
        if (!paths) {
            paths = g_ptr_array_new_with_free_func(g_free);
            g_hash_table_insert(by_device, g_strdup(row.source), paths);
        }
        g_ptr_array_add(paths, g_strdup(row.target));
    }
    close(fd);
    GHashTableIter iter;
    gpointer value;
    g_hash_table_iter_init(&iter, devices);
    while (g_hash_table_iter_next(&iter, NULL, &value)) {
        TuObject* object = TU_OBJECT(((Device*)value)->object);
        TuFilesystem* fs = tu_object_peek_filesystem(object);
        if (!fs)
            continue;
        const char* node = tu_block_get_device(tu_object_peek_block(object));
        GPtrArray* paths = g_hash_table_lookup(by_device, node + strlen("/dev/"));
        const char* empty[] = {NULL};
        if (paths)
            g_ptr_array_add(paths, NULL);
        tu_filesystem_set_mount_points(fs, paths ? (const char* const*)paths->pdata : empty);
        g_dbus_interface_skeleton_flush(G_DBUS_INTERFACE_SKELETON(fs));
    }
    g_hash_table_unref(by_device);
    return matches;
}

static void update_block(Device* d, const Record* r) {
    gboolean partition = r->kind == TU_DEV_PARTITION;
    gboolean usb = r->transport == TU_DISK_USB;
    guint64 size = r->sectors * r->sector_bytes;
    g_autofree char* drive_path = path("drives", partition ? r->parent : r->id);
    g_autofree char* id = g_strdup_printf("tunix-%" G_GUINT64_FORMAT, r->id);
    if (!partition) {
        if (!d->drive) {
            d->drive = tu_object_skeleton_new(drive_path);
            TuDrive* drive = tu_drive_skeleton_new();
            tu_drive_set_id(drive, id);
            tu_drive_set_connection_bus(drive, transport(r));
            tu_drive_set_removable(drive, usb);
            tu_drive_set_media_available(drive, !!(r->flags & TU_DEV_F_READY));
            tu_drive_set_size(drive, size);
            tu_object_skeleton_set_drive(d->drive, drive);
            g_object_unref(drive);
            g_dbus_object_manager_server_export(server, G_DBUS_OBJECT_SKELETON(d->drive));
        }
        TuDrive* drive = tu_object_peek_drive(TU_OBJECT(d->drive));
        tu_drive_set_size(drive, size);
        tu_drive_set_media_available(drive, !!(r->flags & TU_DEV_F_READY));
    }
    TuBlock* block = tu_object_peek_block(TU_OBJECT(d->object));
    if (!block) {
        g_autofree char* node = g_strdup_printf("/dev/disk%" G_GUINT64_FORMAT, r->source - 1);
        g_autofree char* dev = partition ? g_strdup_printf("%sp%u", node, r->unit) : NULL;
        block = tu_block_skeleton_new();
        tu_block_set_id(block, id);
        tu_block_set_device(block, dev ? dev : node);
        tu_block_set_preferred_device(block, dev ? dev : node);
        tu_block_set_device_number(block, r->id);
        tu_block_set_drive(block, drive_path);
        tu_block_set_hint_system(block, !usb);
        tu_block_set_hint_auto(block, FALSE);
        tu_object_skeleton_set_block(d->object, block);
        g_object_unref(block);
        if (partition) {
            g_autofree char* parent = path("block_devices", r->parent);
            TuPartition* part = tu_partition_skeleton_new();
            tu_partition_set_number(part, r->unit);
            tu_partition_set_offset(part, r->first * r->sector_bytes);
            tu_partition_set_size(part, size);
            tu_partition_set_uuid(part, r->partuuid);
            tu_partition_set_table(part, parent);
            tu_object_skeleton_set_partition(d->object, part);
            g_object_unref(part);
        }
    }
    const char* type = filesystem(r);
    tu_block_set_size(block, size);
    tu_block_set_read_only(block, !(r->flags & TU_DEV_F_WRITABLE));
    tu_block_set_id_usage(block, *type ? "filesystem" : "");
    tu_block_set_id_type(block, type);
    tu_block_set_id_uuid(block, r->uuid);
    // A snapshot may supersede the last event delivered to this bridge.
    // Withdraw a lost filesystem together with any outstanding approval.
    TuFilesystem* previous = tu_object_peek_filesystem(TU_OBJECT(d->object));
    if (!*type && previous) {
        media_removed(r->id);
        tu_object_skeleton_set_filesystem(d->object, NULL);
    } else if (*type && !previous) {
        TuFilesystem* fs = tu_filesystem_skeleton_new();
        const char* empty[] = {NULL};
        tu_filesystem_set_mount_points(fs, empty);
        media_bind(fs, r->id);
        tu_object_skeleton_set_filesystem(d->object, fs);
        g_object_unref(fs);
    }
}

static void publish(const Record* r) {
    if (!r->id || r->kind == TU_DEV_POLICY)
        return;
    if (r->flags & TU_DEV_F_REMOVING) {
        g_hash_table_remove(devices, &r->id);
        return;
    }
    gboolean block = r->kind == TU_DEV_DISK || r->kind == TU_DEV_PARTITION;
    Device* d = g_hash_table_lookup(devices, &r->id);
    gboolean fresh = !d;
    if (fresh) {
        d = g_new0(Device, 1);
        d->id = r->id;
        g_autofree char* name = path(block ? "block_devices" : "devices", d->id);
        d->object = tu_object_skeleton_new(name);
        TuDevice* iface = tu_device_skeleton_new();
        tu_object_skeleton_set_device(d->object, iface);
        g_object_unref(iface);
        g_hash_table_insert(devices, &d->id, d);
    }
    d->seen = TRUE;
    TuDevice* iface = tu_object_peek_device(TU_OBJECT(d->object));
    tu_device_set_identity(iface, r->id);
    tu_device_set_parent(iface, r->parent);
    tu_device_set_kind(iface, kind(r));
    tu_device_set_flags(iface, r->flags);
    tu_device_set_driver(iface, r->driver);
    tu_device_set_vendor(iface, r->vendor);
    tu_device_set_product(iface, r->product);
    if (block)
        update_block(d, r);
    if (fresh)
        g_dbus_object_manager_server_export(server, G_DBUS_OBJECT_SKELETON(d->object));
}

// A snapshot advances the native cursor at its own sequence. Reconcile by
// identity on overflow so surviving objects retain their bus paths.
static gboolean rescan(int fd) {
    struct tunix_device_list list = {0};
    if (tunix_device_snapshot(fd, &list))
        return FALSE;
    GHashTableIter it;
    gpointer value;
    g_hash_table_iter_init(&it, devices);
    while (g_hash_table_iter_next(&it, NULL, &value))
        ((Device*)value)->seen = FALSE;
    for (size_t i = 0; i < list.count; ++i)
        publish(&list.records[i]);
    tunix_device_list_free(&list);
    g_hash_table_iter_init(&it, devices);
    while (g_hash_table_iter_next(&it, NULL, &value))
        if (!((Device*)value)->seen)
            g_hash_table_iter_remove(&it);
    return TRUE;
}

// Mount changes also arrive from other tools and from propagated views.
// Acknowledge before rescanning so a racing change stays readable.
static gboolean topology_changed(int fd, GIOCondition condition, gpointer data) {
    uint64_t revision;
    ssize_t n;
    do
        n = read(fd, &revision, sizeof revision);
    while (n < 0 && errno == EINTR);
    if (n < 0 && errno == EAGAIN && !(condition & (G_IO_HUP | G_IO_ERR | G_IO_NVAL)))
        return G_SOURCE_CONTINUE;
    GArray* state = n == sizeof revision ? mounts_for(NULL) : NULL;
    if (!state) {
        g_main_loop_quit(data);
        return G_SOURCE_REMOVE;
    }
    g_array_unref(state);
    return G_SOURCE_CONTINUE;
}

static gboolean events(int fd, GIOCondition condition, gpointer data) {
    gboolean refresh = FALSE;
    if (condition & (G_IO_HUP | G_IO_NVAL))
        goto lost;
    // Yield to pending bus calls between device batches. The event journal
    // and a fresh snapshot, not this dispatch quantum, determine capacity.
    for (unsigned i = 0; i < 64; ++i) {
        struct tunix_device_event event;
        ssize_t n = read(fd, &event, sizeof event);
        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0 && errno == EAGAIN)
            break;
        if (n < 0 && errno == EOVERFLOW && rescan(fd)) {
            refresh = TRUE;
            break;
        }
        if (n != sizeof event)
            goto lost;
        if (event.action == TU_DEV_REMOVE || event.action == TU_DEV_REMOVING)
            g_hash_table_remove(devices, &event.device.id);
        else
            publish(&event.device);
        refresh |= event.device.kind == TU_DEV_PARTITION;
    }
    if (refresh) {
        GArray* state = mounts_for(NULL);
        if (!state)
            goto lost;
        g_array_unref(state);
    }
    return G_SOURCE_CONTINUE;
lost:
    g_main_loop_quit(data); // runit restores a complete view, never stale rows
    return G_SOURCE_REMOVE;
}

static gboolean get_blocks(TuManager* manager, GDBusMethodInvocation* call, GVariant* options,
                           gpointer data) {
    (void)data;
    if (g_variant_n_children(options)) {
        g_dbus_method_invocation_return_dbus_error(call, FAILURE "NotSupported", "Unknown option");
        return TRUE;
    }
    GHashTableIter it;
    gpointer value;
    GPtrArray* rows = g_ptr_array_new();
    g_hash_table_iter_init(&it, devices);
    while (g_hash_table_iter_next(&it, NULL, &value)) {
        Device* d = value;
        if (tu_object_peek_block(TU_OBJECT(d->object)))
            g_ptr_array_add(rows, (gpointer)object_path(d->object));
    }
    g_ptr_array_add(rows, NULL);
    tu_manager_complete_get_block_devices(manager, call, (const char* const*)rows->pdata);
    g_ptr_array_unref(rows);
    return TRUE;
}

static void lost_name(GDBusConnection* bus, const char* name, gpointer loop) {
    (void)bus;
    (void)name;
    g_main_loop_quit(loop);
}

int main(void) {
    // No privileged initialization. The locked package account is the only
    // principal allowed to own this well-known name on the system bus.
    struct passwd* user = getpwnam("udisks");
    if (!user || !tunix_system_account_matches("udisks", user->pw_uid, user->pw_gid))
        return 1;
    uid_t uid = user->pw_uid;
    gid_t gid = user->pw_gid;
    if ((!getuid() &&
         (setgroups(0, NULL) || setresgid(gid, gid, gid) || setresuid(uid, uid, uid))) ||
        getuid() != uid || geteuid() != uid || getgid() != gid || getegid() != gid ||
        getgroups(0, NULL) != 0)
        return 1;

    // Arm both streams before the initial snapshots. Neither descriptor
    // authorizes access to storage or to the compositor's media tickets.
    const struct tunix_mount_request request = {
        .version = TU_MOUNT_VERSION,
        .bytes = sizeof request,
        .operation = TU_MOUNT_WATCH,
        .handle = -1,
    };
    int mount_fd = tunix_mount_control(&request);
    int fd = tunix_device_watch(0, O_NONBLOCK);
    if (fd < 0 || mount_fd < 0)
        return 1;
    GMainLoop* loop = g_main_loop_new(NULL, FALSE);
    GDBusConnection* bus = g_bus_get_sync(G_BUS_TYPE_SYSTEM, NULL, NULL);
    if (!bus)
        return 1;
    server = g_dbus_object_manager_server_new(ROOT);
    devices = g_hash_table_new_full(g_int64_hash, g_int64_equal, NULL, retire);
    TuObjectSkeleton* object = tu_object_skeleton_new(MANAGER);
    TuManager* manager = tu_manager_skeleton_new();
    const char* types[] = {"ext2", "ext4", "vfat", NULL};
    tu_manager_set_version(manager, "1.0+tunix");
    tu_manager_set_supported_filesystems(manager, types);
    g_signal_connect(manager, "handle-get-block-devices", G_CALLBACK(get_blocks), NULL);
    tu_object_skeleton_set_manager(object, manager);
    g_object_unref(manager);
    TuMedia* media = tu_media_skeleton_new();
    media_init(media);
    tu_object_skeleton_set_media(object, media);
    g_object_unref(media);
    g_dbus_object_manager_server_export(server, G_DBUS_OBJECT_SKELETON(object));
    g_object_unref(object);
    if (!rescan(fd))
        return 1;
    GArray* state = mounts_for(NULL);
    if (!state)
        return 1;
    g_array_unref(state);
    g_unix_fd_add(fd, G_IO_IN | G_IO_ERR | G_IO_HUP, events, loop);
    g_unix_fd_add(mount_fd, G_IO_IN | G_IO_ERR | G_IO_HUP, topology_changed, loop);
    g_dbus_object_manager_server_set_connection(server, bus);
    g_bus_own_name_on_connection(bus, BUS, G_BUS_NAME_OWNER_FLAGS_DO_NOT_QUEUE, NULL, lost_name,
                                 loop, NULL);
    g_main_loop_run(loop);
    return 1;
}
