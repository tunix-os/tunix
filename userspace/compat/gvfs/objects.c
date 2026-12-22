// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "volumes.h"

// Distinct interfaces matter. An unmounted volume is never a mount, and
// physically removable media does not imply support for electrical eject.
typedef GObjectClass TuItemClass;
G_DEFINE_ABSTRACT_TYPE(TuItem, tu_item, G_TYPE_OBJECT)

static void drive_interface(GDriveIface* iface);
static void volume_interface(GVolumeIface* iface);
static void mount_interface(GMountIface* iface);

typedef TuItem TuDrive;
typedef TuItemClass TuDriveClass;
G_DEFINE_TYPE_WITH_CODE(TuDrive, tu_drive, tu_item_get_type(),
                        G_IMPLEMENT_INTERFACE(G_TYPE_DRIVE, drive_interface))

typedef TuItem TuVolume;
typedef TuItemClass TuVolumeClass;
G_DEFINE_TYPE_WITH_CODE(TuVolume, tu_volume, tu_item_get_type(),
                        G_IMPLEMENT_INTERFACE(G_TYPE_VOLUME, volume_interface))

typedef TuItem TuMount;
typedef TuItemClass TuMountClass;
G_DEFINE_TYPE_WITH_CODE(TuMount, tu_mount, tu_item_get_type(),
                        G_IMPLEMENT_INTERFACE(G_TYPE_MOUNT, mount_interface))

static void tu_item_finalize(GObject* object) {
    TuItem* item = (TuItem*)object;
    g_weak_ref_clear(&item->monitor);
    g_clear_object(&item->parent);
    g_free(item->device);
    g_free(item->uuid);
    g_free(item->path);
    g_free(item->name);
    G_OBJECT_CLASS(tu_item_parent_class)->finalize(object);
}

static void tu_item_class_init(TuItemClass* klass) {
    klass->finalize = tu_item_finalize;
}

static void tu_item_init(TuItem* item) {
    g_weak_ref_init(&item->monitor, NULL);
}

static void tu_drive_init(TuDrive* item) {
    item->kind = DRIVE;
}

static void tu_volume_init(TuVolume* item) {
    item->kind = VOLUME;
}

static void tu_mount_init(TuMount* item) {
    item->kind = MOUNT;
}

static void tu_drive_class_init(TuDriveClass* klass) {
    (void)klass;
}

static void tu_volume_class_init(TuVolumeClass* klass) {
    (void)klass;
}

static void tu_mount_class_init(TuMountClass* klass) {
    (void)klass;
}

TuItem* item_new(Kind kind, TuMonitor* monitor, TuItem* parent, const ItemInfo* info) {
    GType type = kind == DRIVE    ? tu_drive_get_type()
                 : kind == VOLUME ? tu_volume_get_type()
                                  : tu_mount_get_type();
    TuItem* item = g_object_new(type, NULL);
    g_weak_ref_set(&item->monitor, monitor);
    item->parent = parent ? g_object_ref(parent) : NULL;
    item->id = info->id;
    item->revision = info->revision;
    item->name = g_strdup(info->name);
    item->device = g_strdup(info->device);
    item->uuid = g_strdup(info->uuid);
    item->path = g_strdup(info->path);
    item->usb = info->usb;
    item->ready = info->ready;
    item->writable = info->writable;
    item->personal = info->personal;
    return item;
}

gboolean item_matches(TuItem* item, TuItem* parent, const ItemInfo* info) {
    return item && item->parent == parent && item->revision == info->revision &&
           item->usb == info->usb && item->ready == info->ready &&
           item->writable == info->writable && item->personal == info->personal &&
           !g_strcmp0(item->device, info->device) && !g_strcmp0(item->name, info->name) &&
           !g_strcmp0(item->uuid, info->uuid) && !g_strcmp0(item->path, info->path);
}

static GIcon* icon(TuItem* item, gboolean symbolic) {
    const char* base = item->usb ? "drive-removable-media" : "drive-harddisk";
    g_autofree char* name = g_strconcat(base, symbolic ? "-symbolic" : "", NULL);
    return g_themed_icon_new_with_default_fallbacks(name);
}

static char* identifier(TuItem* item, const char* kind) {
    if (g_str_equal(kind, G_VOLUME_IDENTIFIER_KIND_UNIX_DEVICE))
        return g_strdup(item->device);
    if (g_str_equal(kind, G_VOLUME_IDENTIFIER_KIND_UUID))
        return g_strdup(item->uuid);
    return NULL;
}

static char** identifiers(TuItem* item) {
    const char* names[] = {G_VOLUME_IDENTIFIER_KIND_UNIX_DEVICE,
                           item->uuid ? G_VOLUME_IDENTIFIER_KIND_UUID : NULL, NULL};
    return g_strdupv((char**)names);
}

static char* drive_name(GDrive* d) {
    return g_strdup(((TuItem*)d)->name);
}

static GIcon* drive_icon(GDrive* d) {
    return icon((TuItem*)d, FALSE);
}

static GIcon* drive_symbol(GDrive* d) {
    return icon((TuItem*)d, TRUE);
}

static GList* volumes(GDrive* d) {
    return item_children((TuItem*)d);
}

static gboolean removable(GDrive* d) {
    return ((TuItem*)d)->usb;
}

static gboolean ready(GDrive* d) {
    return ((TuItem*)d)->ready;
}

static gboolean automatic(GDrive* d) {
    (void)d;
    return TRUE;
}

static gboolean drive_no(GDrive* d) {
    (void)d;
    return FALSE;
}

static char** drive_ids(GDrive* d) {
    return identifiers((TuItem*)d);
}

static char* drive_id(GDrive* d, const char* kind) {
    return identifier((TuItem*)d, kind);
}

static gboolean has_volumes(GDrive* d) {
    g_autoptr(GVolume) first = G_VOLUME(item_first_child((TuItem*)d));
    return first != NULL;
}

static void drive_interface(GDriveIface* iface) {
    iface->get_name = drive_name;
    iface->get_icon = drive_icon;
    iface->get_symbolic_icon = drive_symbol;
    iface->get_identifier = drive_id;
    iface->enumerate_identifiers = drive_ids;
    iface->get_volumes = volumes;
    iface->has_volumes = has_volumes;
    iface->is_removable = removable;
    iface->is_media_removable = removable;
    iface->has_media = ready;
    iface->is_media_check_automatic = automatic;
    iface->can_eject = drive_no;
    iface->can_poll_for_media = drive_no;
}

static char* volume_name(GVolume* v) {
    return g_strdup(((TuItem*)v)->name);
}

static GIcon* volume_icon(GVolume* v) {
    return icon((TuItem*)v, FALSE);
}

static GIcon* volume_symbol(GVolume* v) {
    return icon((TuItem*)v, TRUE);
}

static char* volume_uuid(GVolume* v) {
    return g_strdup(((TuItem*)v)->uuid);
}

static char** volume_ids(GVolume* v) {
    return identifiers((TuItem*)v);
}

static char* volume_id(GVolume* v, const char* kind) {
    return identifier((TuItem*)v, kind);
}

static gboolean volume_no(GVolume* v) {
    (void)v;
    return FALSE;
}

static GDrive* volume_drive(GVolume* v) {
    return G_DRIVE(g_object_ref(((TuItem*)v)->parent));
}

static GMount* volume_mount(GVolume* v) {
    return G_MOUNT(item_first_child((TuItem*)v));
}

static gboolean can_mount(GVolume* v) {
    TuItem* item = (TuItem*)v;
    if (!item->usb || !item->ready || !item_current(item))
        return FALSE;
    g_autoptr(GMount) mount = volume_mount(v);
    return !mount;
}

static void mount_volume(GVolume* v, GMountMountFlags flags, GMountOperation* op,
                         GCancellable* cancel, GAsyncReadyCallback done, gpointer data) {
    (void)op; // The foreground desktop owns the confirmation dialog.
    media_begin((TuItem*)v, flags, cancel, done, data);
}

static gboolean mount_finish(GVolume* v, GAsyncResult* result, GError** error) {
    g_return_val_if_fail(g_task_is_valid(result, v), FALSE);
    return g_task_propagate_boolean(G_TASK(result), error);
}

static void volume_interface(GVolumeIface* iface) {
    iface->get_name = volume_name;
    iface->get_icon = volume_icon;
    iface->get_symbolic_icon = volume_symbol;
    iface->get_drive = volume_drive;
    iface->get_mount = volume_mount;
    iface->get_uuid = volume_uuid;
    iface->get_identifier = volume_id;
    iface->enumerate_identifiers = volume_ids;
    iface->can_mount = can_mount;
    iface->can_eject = volume_no;
    iface->should_automount = volume_no;
    iface->mount_fn = mount_volume;
    iface->mount_finish = mount_finish;
}

static char* mount_name(GMount* m) {
    return g_strdup(((TuItem*)m)->name);
}

static GIcon* mount_icon(GMount* m) {
    return icon((TuItem*)m, FALSE);
}

static GIcon* mount_symbol(GMount* m) {
    return icon((TuItem*)m, TRUE);
}

static char* mount_uuid(GMount* m) {
    return g_strdup(((TuItem*)m)->uuid);
}

static GFile* mount_root(GMount* m) {
    return g_file_new_for_path(((TuItem*)m)->path);
}

static gboolean mount_no(GMount* m) {
    (void)m;
    return FALSE;
}

static GVolume* mount_volume_owner(GMount* m) {
    return G_VOLUME(g_object_ref(((TuItem*)m)->parent));
}

static GDrive* mount_drive(GMount* m) {
    return volume_drive(G_VOLUME(((TuItem*)m)->parent));
}

static gboolean can_unmount(GMount* m) {
    TuItem* item = (TuItem*)m;
    return item->personal && item_current(item);
}

static void unmount_volume(GMount* m, GMountUnmountFlags flags, GCancellable* cancel,
                           GAsyncReadyCallback done, gpointer data) {
    media_begin((TuItem*)m, flags, cancel, done, data);
}

static gboolean unmount_finish(GMount* m, GAsyncResult* result, GError** error) {
    g_return_val_if_fail(g_task_is_valid(result, m), FALSE);
    return g_task_propagate_boolean(G_TASK(result), error);
}

static void mount_interface(GMountIface* iface) {
    iface->get_name = mount_name;
    iface->get_icon = mount_icon;
    iface->get_symbolic_icon = mount_symbol;
    iface->get_root = mount_root;
    iface->get_uuid = mount_uuid;
    iface->get_drive = mount_drive;
    iface->get_volume = mount_volume_owner;
    iface->can_unmount = can_unmount;
    iface->can_eject = mount_no;
    iface->unmount = unmount_volume;
    iface->unmount_finish = unmount_finish;
}
