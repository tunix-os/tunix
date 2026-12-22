// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

// Native enumeration never needs an activated daemon or mount authority.
#include "volumes.h"
#include <errno.h>
#include <fcntl.h>
#include <glib-unix.h>
#include <string.h>
#include <unistd.h>

typedef struct {
    GHashTable* by_id[KINDS]; ///< Strong references, keyed by immutable item IDs.
    GHashTable* children;     ///< Borrowed edges, indexed for linear Computer enumeration.
} Catalog;

struct TuMonitor {
    GNativeVolumeMonitor base;
    Catalog* current;
    gboolean stale, updating;
    int devices, mounts;
    guint device_source, mount_source, retry_source, retry_delay;
};

// GIO creates one native monitor per process. Its static path lookup can
// also run on a GTask worker. Only exchange immutable views and take item
// references under this lock. Never run guest I/O or callbacks with it held.
static GMutex gate;
static Catalog* published; // Borrowed while the owning monitor remains live.

typedef GNativeVolumeMonitorClass TuMonitorClass;
G_DEFINE_TYPE(TuMonitor, tu_monitor, G_TYPE_NATIVE_VOLUME_MONITOR)

static Catalog* catalog_new(void) {
    Catalog* view = g_new0(Catalog, 1);
    for (int i = 0; i < KINDS; i++)
        view->by_id[i] = g_hash_table_new_full(g_int64_hash, g_int64_equal, NULL, g_object_unref);
    view->children = g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL,
                                           (GDestroyNotify)g_ptr_array_unref);
    return view;
}

static void catalog_free(Catalog* view) {
    if (!view)
        return;
    g_hash_table_unref(view->children);
    for (int i = 0; i < KINDS; i++)
        g_hash_table_unref(view->by_id[i]);
    g_free(view);
}

static TuItem* add_item(TuMonitor* owner, Catalog* view, Kind kind, TuItem* parent,
                        const ItemInfo* info) {
    // Refresh runs in the default context. Nothing mutates a published graph.
    TuItem* old = owner && owner->current
                      ? g_hash_table_lookup(owner->current->by_id[kind], &info->id)
                      : NULL;
    TuItem* item =
        item_matches(old, parent, info) ? g_object_ref(old) : item_new(kind, owner, parent, info);
    g_hash_table_insert(view->by_id[kind], &item->id, item);
    if (parent) {
        GPtrArray* links = g_hash_table_lookup(view->children, parent);
        if (!links) {
            links = g_ptr_array_new();
            g_hash_table_insert(view->children, parent, links);
        }
        g_ptr_array_add(links, item);
    }
    return item;
}

GList* item_children(TuItem* item) {
    TuMonitor* owner = g_weak_ref_get(&item->monitor);
    if (!owner)
        return NULL;
    GList* result = NULL;
    g_mutex_lock(&gate);
    GPtrArray* links = g_hash_table_lookup(owner->current->children, item);
    if (links)
        for (guint i = links->len; i > 0; --i)
            result = g_list_prepend(result, g_object_ref(links->pdata[i - 1]));
    g_mutex_unlock(&gate);
    g_object_unref(owner);
    return result;
}

TuItem* item_first_child(TuItem* item) {
    TuMonitor* owner = g_weak_ref_get(&item->monitor);
    if (!owner)
        return NULL;
    g_mutex_lock(&gate);
    GPtrArray* links = g_hash_table_lookup(owner->current->children, item);
    TuItem* first = links ? g_object_ref(links->pdata[0]) : NULL;
    g_mutex_unlock(&gate);
    g_object_unref(owner);
    return first;
}

gboolean item_current(TuItem* item) {
    TuMonitor* owner = g_weak_ref_get(&item->monitor);
    if (!owner)
        return FALSE;
    g_mutex_lock(&gate);
    gboolean current =
        !owner->stale && g_hash_table_lookup(owner->current->by_id[item->kind], &item->id) == item;
    g_mutex_unlock(&gate);
    g_object_unref(owner);
    return current;
}

static const char* transport(unsigned type) {
    switch (type) {
    case TU_DISK_USB:
        return "USB";
    case TU_DISK_AHCI:
        return "SATA";
    case TU_DISK_NVME:
        return "NVMe";
    default:
        return "Disk";
    }
}

static const char* filesystem(unsigned type) {
    switch (type) {
    case TU_DEV_FS_EXT2:
        return "ext2";
    case TU_DEV_FS_EXT4:
        return "ext4";
    case TU_DEV_FS_FAT32:
        return "FAT32";
    default:
        return NULL;
    }
}

static gboolean usable(const struct tunix_device_record* r) {
    return (r->flags & TU_DEV_F_READY) &&
           !(r->flags & (TU_DEV_F_BUSY | TU_DEV_F_FAULT | TU_DEV_F_REMOVING));
}

// Join device snapshots by parent identity. Source names describe the join
// to a mount row only. No mount method ever sends the name to the broker.
static void collect_devices(TuMonitor* owner, Catalog* view, GHashTable* sources,
                            const struct tunix_device_list* list) {
    for (size_t i = 0; i < list->count; i++) {
        const struct tunix_device_record* r = &list->records[i];
        if (r->kind != TU_DEV_DISK || !r->source || (r->flags & TU_DEV_F_REMOVING))
            continue;
        g_autofree char* device = g_strdup_printf("/dev/disk%" G_GUINT64_FORMAT, r->source - 1);
        g_autofree char* size = g_format_size(r->sectors * r->sector_bytes);
        g_autofree char* name =
            g_strdup_printf("%s %s (%s)", size, transport(r->transport), device + strlen("/dev/"));
        ItemInfo info = {.id = r->id,
                         .device = device,
                         .name = name,
                         .usb = r->transport == TU_DISK_USB,
                         .ready = usable(r)};
        add_item(owner, view, DRIVE, NULL, &info);
    }
    for (size_t i = 0; i < list->count; i++) {
        const struct tunix_device_record* r = &list->records[i];
        if (r->kind != TU_DEV_PARTITION || !usable(r) || !filesystem(r->filesystem))
            continue;
        TuItem* drive = g_hash_table_lookup(view->by_id[DRIVE], &r->parent);
        if (!drive || !drive->ready)
            continue;
        g_autofree char* device = g_strdup_printf("%sp%u", drive->device, r->unit);
        g_autofree char* size = g_format_size(r->sectors * r->sector_bytes);
        g_autofree char* name = g_strdup_printf("%s %s (%s)", size, filesystem(r->filesystem),
                                                device + strlen("/dev/"));
        ItemInfo info = {.id = r->id,
                         .revision = r->revision,
                         .device = device,
                         .name = name,
                         .uuid = *r->uuid ? r->uuid : NULL,
                         .usb = drive->usb,
                         .ready = TRUE,
                         .writable = !!(r->flags & TU_DEV_F_WRITABLE)};
        TuItem* volume = add_item(owner, view, VOLUME, drive, &info);
        g_hash_table_insert(sources, volume->device + strlen("/dev/"), volume);
    }
}

static int open_topology(unsigned operation) {
    const struct tunix_mount_request request = {
        .version = TU_MOUNT_VERSION,
        .bytes = sizeof request,
        .operation = operation,
        .handle = -1,
    };
    return tunix_mount_control(&request);
}

static gboolean collect_mounts(TuMonitor* owner, Catalog* view, GHashTable* sources) {
    int fd = open_topology(TU_MOUNT_SNAPSHOT);
    if (fd < 0)
        return FALSE;
    struct tunix_mount_record row;
    ssize_t n;
    for (;;) {
        n = read(fd, &row, sizeof row);
        if (n < 0 && errno == EINTR)
            continue;
        if (n != sizeof row)
            break;
        TuItem* volume = g_hash_table_lookup(sources, row.source);
        if (!volume)
            continue; // Internal and synthetic filesystems have no block volume.
        g_autofree char* personal =
            g_strdup_printf("/run/media/%u/%" G_GUINT64_FORMAT, geteuid(), volume->id);
        ItemInfo info = {.id = row.attachment,
                         .device = volume->device,
                         .name = volume->name,
                         .uuid = volume->uuid,
                         .usb = volume->usb,
                         .path = row.target,
                         .writable = !(row.options & TU_MOUNT_RO),
                         .personal = volume->usb && !strcmp(row.target, personal)};
        add_item(owner, view, MOUNT, volume, &info);
    }
    close(fd);
    return n == 0;
}

static Catalog* capture(TuMonitor* owner) {
    struct tunix_device_list list = {0};
    if (tunix_device_snapshot(owner ? owner->devices : -1, &list))
        return NULL;
    Catalog* view = catalog_new();
    g_autoptr(GHashTable) sources = g_hash_table_new(g_str_hash, g_str_equal);
    collect_devices(owner, view, sources, &list);
    tunix_device_list_free(&list);
    if (!collect_mounts(owner, view, sources)) {
        catalog_free(view);
        return NULL;
    }
    return view;
}

// A caller can enter GIO recursively while handling a signal. The entire
// next view is visible before any callbacks and both sets retain their items.
static void announce(TuMonitor* owner, Catalog* old, Catalog* view) {
    static const char* const added[] = {"drive-connected", "volume-added", "mount-added"};
    static const char* const removed[] = {"drive-disconnected", "volume-removed", "mount-removed"};
    static const char* const retired[] = {"disconnected", "removed", "unmounted"};
    static const char* const changed[] = {"drive-changed", "volume-changed", "mount-changed"};
    GHashTableIter it;
    gpointer key, item;
    for (int k = MOUNT; k >= DRIVE; --k) {
        g_hash_table_iter_init(&it, old->by_id[k]);
        while (g_hash_table_iter_next(&it, &key, &item)) {
            if (g_hash_table_lookup(view->by_id[k], key) == item)
                continue;
            g_signal_emit_by_name(owner, removed[k], item);
            g_signal_emit_by_name(item, retired[k]);
        }
    }
    for (int k = DRIVE; k <= MOUNT; ++k) {
        g_hash_table_iter_init(&it, view->by_id[k]);
        while (g_hash_table_iter_next(&it, &key, &item)) {
            if (g_hash_table_lookup(old->by_id[k], key) != item) {
                g_signal_emit_by_name(owner, added[k], item);
                continue;
            }
            GPtrArray* a = g_hash_table_lookup(old->children, item);
            GPtrArray* b = g_hash_table_lookup(view->children, item);
            if (a == b || (a && b && a->len == b->len &&
                           !memcmp(a->pdata, b->pdata, a->len * sizeof(gpointer))))
                continue;
            g_signal_emit_by_name(owner, changed[k], item);
            g_signal_emit_by_name(item, "changed");
        }
    }
}

static gboolean retry(gpointer data);

static void disarm(TuMonitor* owner) {
    g_clear_handle_id(&owner->mount_source, g_source_remove);
    g_clear_handle_id(&owner->device_source, g_source_remove);
    if (owner->devices >= 0)
        close(owner->devices);
    if (owner->mounts >= 0)
        close(owner->mounts);
    owner->devices = owner->mounts = -1;
}

static gboolean changed(int fd, GIOCondition condition, gpointer data) {
    (void)fd;
    (void)condition;
    TuMonitor* owner = g_object_ref(data);
    monitor_refresh(owner);
    g_object_unref(owner);
    return G_SOURCE_CONTINUE;
}

gboolean monitor_refresh(TuMonitor* owner) {
    if (owner->updating)
        return FALSE;
    owner->updating = TRUE;
    if (owner->devices < 0) {
        owner->devices = tunix_device_watch(
            TU_DEV_MASK(TU_DEV_DISK) | TU_DEV_MASK(TU_DEV_PARTITION), O_NONBLOCK);
        if (owner->devices >= 0)
            owner->mounts = open_topology(TU_MOUNT_WATCH);
    }
    // Acknowledge topology first. A successful device snapshot advances
    // even an overflowed cursor. Any later change will re-arm the sources.
    guint64 revision;
    Catalog* next = NULL;
    if (owner->mounts >= 0) {
        ssize_t n;
        do
            n = read(owner->mounts, &revision, sizeof revision);
        while (n < 0 && errno == EINTR);
        if (n == sizeof revision || (n < 0 && errno == EAGAIN))
            next = capture(owner);
    }
    const gboolean denied = !next && (errno == EPERM || errno == EACCES || errno == ENOSYS);

    g_mutex_lock(&gate);
    Catalog* old = owner->current;
    owner->stale = !next;
    if (next)
        owner->current = next;
    if (next || published == old)
        published = next;
    g_mutex_unlock(&gate);

    if (!next) {
        // Never treat a failed snapshot as a mass unplug. Keep the last
        // complete display, disallow actions and park until a retry.
        disarm(owner);
        // A confined client cannot regain ambient discovery by polling.
        if (!denied && !owner->retry_source) {
            owner->retry_delay = MIN(owner->retry_delay ? owner->retry_delay * 2 : 100, 5000);
            owner->retry_source = g_timeout_add(owner->retry_delay, retry, owner);
        }
    } else {
        if (!owner->device_source) {
            GIOCondition events = G_IO_IN | G_IO_ERR | G_IO_HUP | G_IO_NVAL;
            owner->device_source = g_unix_fd_add(owner->devices, events, changed, owner);
            owner->mount_source = g_unix_fd_add(owner->mounts, events, changed, owner);
        }
        g_clear_handle_id(&owner->retry_source, g_source_remove);
        owner->retry_delay = 0;
        if (old) {
            announce(owner, old, next);
            catalog_free(old);
        }
    }
    owner->updating = FALSE;
    return next != NULL;
}

static gboolean retry(gpointer data) {
    TuMonitor* owner = g_object_ref(data);
    owner->retry_source = 0;
    monitor_refresh(owner);
    g_object_unref(owner);
    return G_SOURCE_REMOVE;
}

static GList* list_items(GVolumeMonitor* monitor, Kind kind) {
    TuMonitor* owner = (TuMonitor*)monitor;
    GList* result = NULL;
    g_mutex_lock(&gate);
    GHashTableIter it;
    gpointer item;
    g_hash_table_iter_init(&it, owner->current->by_id[kind]);
    while (g_hash_table_iter_next(&it, NULL, &item))
        result = g_list_prepend(result, g_object_ref(item));
    g_mutex_unlock(&gate);
    return result;
}

static GList* drives(GVolumeMonitor* m) {
    return list_items(m, DRIVE);
}

static GList* volumes(GVolumeMonitor* m) {
    return list_items(m, VOLUME);
}

static GList* mounts(GVolumeMonitor* m) {
    return list_items(m, MOUNT);
}

static TuItem* find_uuid(GVolumeMonitor* monitor, Kind kind, const char* uuid) {
    TuMonitor* owner = (TuMonitor*)monitor;
    TuItem* match = NULL;
    g_mutex_lock(&gate);
    GHashTableIter it;
    gpointer data;
    g_hash_table_iter_init(&it, owner->current->by_id[kind]);
    while (g_hash_table_iter_next(&it, NULL, &data)) {
        TuItem* item = data;
        if (item->uuid && !g_ascii_strcasecmp(uuid, item->uuid)) {
            // A cloned disk may have the same filesystem UUID. Match
            // devfs and decline ambiguous aliases instead of guessing.
            if (match) {
                match = NULL;
                break;
            }
            match = item;
        }
    }
    if (match)
        g_object_ref(match);
    g_mutex_unlock(&gate);
    return match;
}

static GVolume* volume_by_uuid(GVolumeMonitor* m, const char* uuid) {
    return G_VOLUME(find_uuid(m, VOLUME, uuid));
}

static GMount* mount_by_uuid(GVolumeMonitor* m, const char* uuid) {
    return G_MOUNT(find_uuid(m, MOUNT, uuid));
}

static GMount* mount_by_path(const char* path, GCancellable* cancel) {
    // A path can be reused before the main loop processes an unmount.
    // Require the exact attachment from this caller's namespace snapshot.
    if (g_cancellable_is_cancelled(cancel))
        return NULL;
    int fd = open_topology(TU_MOUNT_SNAPSHOT);
    if (fd < 0)
        return NULL;
    struct tunix_mount_record row;
    ssize_t n;
    do {
        do
            n = read(fd, &row, sizeof row);
        while (n < 0 && errno == EINTR);
    } while (n == sizeof row && strcmp(row.target, path));
    close(fd);
    if (n != sizeof row || g_cancellable_is_cancelled(cancel))
        return NULL;

    g_mutex_lock(&gate);
    TuItem* live = published ? g_hash_table_lookup(published->by_id[MOUNT], &row.attachment) : NULL;
    if (live)
        g_object_ref(live);
    g_mutex_unlock(&gate);
    if (live)
        return G_MOUNT(live);

    // GFile also works without an application volume monitor. A detached
    // description is useful for display but cannot initiate a media action.
    Catalog* view = capture(NULL);
    if (!view)
        return NULL;
    GMount* match = g_hash_table_lookup(view->by_id[MOUNT], &row.attachment);
    if (match)
        g_object_ref(match);
    catalog_free(view);
    return match;
}

static void tu_monitor_finalize(GObject* object) {
    TuMonitor* owner = (TuMonitor*)object;
    disarm(owner);
    g_clear_handle_id(&owner->retry_source, g_source_remove);
    g_mutex_lock(&gate);
    if (published == owner->current)
        published = NULL;
    g_mutex_unlock(&gate);
    catalog_free(owner->current);
    G_OBJECT_CLASS(tu_monitor_parent_class)->finalize(object);
}

static gboolean supported(void) {
    return TRUE;
}

static void tu_monitor_class_init(TuMonitorClass* klass) {
    GObjectClass* object = G_OBJECT_CLASS(klass);
    GVolumeMonitorClass* monitor = G_VOLUME_MONITOR_CLASS(klass);
    object->finalize = tu_monitor_finalize;
    monitor->is_supported = supported;
    monitor->get_connected_drives = drives;
    monitor->get_volumes = volumes;
    monitor->get_mounts = mounts;
    monitor->get_volume_for_uuid = volume_by_uuid;
    monitor->get_mount_for_uuid = mount_by_uuid;
    klass->get_mount_for_mount_path = mount_by_path;
}

static void tu_monitor_init(TuMonitor* owner) {
    owner->devices = owner->mounts = -1;
    if (!monitor_refresh(owner))
        owner->current = catalog_new();
}

G_MODULE_EXPORT void g_io_module_load(GIOModule* module) {
    // Static GTypes and asynchronous callbacks keep code pointers for the
    // process lifetime. The module is loaded lazily on first volume query.
    g_type_module_use(G_TYPE_MODULE(module));
    g_io_extension_point_implement(G_NATIVE_VOLUME_MONITOR_EXTENSION_POINT_NAME,
                                   tu_monitor_get_type(), "tunix", 20);
}

G_MODULE_EXPORT void g_io_module_unload(GIOModule* module) {
    (void)module;
}

G_MODULE_EXPORT char** g_io_module_query(void) {
    return g_strsplit(G_NATIVE_VOLUME_MONITOR_EXTENSION_POINT_NAME, ",", -1);
}
