// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <gio/gio.h>
#include <tunix/device_manager.h>
#include <tunix/hardware_info.h>
#include <tunix/mount.h>

typedef enum { DRIVE, VOLUME, MOUNT, KINDS } Kind;
typedef struct TuMonitor TuMonitor;

/** Shared implementation of the three distinct GIO objects. Items own their
 * parent, never their children. All fields are immutable after publication.
 * A reference to an unplugged item remains usable for display. It cannot
 * resolve new children or authorize a replacement device. */
typedef struct TuItem {
    GObject base;
    GWeakRef monitor;
    struct TuItem* parent;
    Kind kind;
    guint64 id;       ///< Device identity or namespace attachment identity.
    guint64 revision; ///< Disk layout generation for media requests.
    char* device;     ///< Descriptive /dev name, never used as authority.
    char *name, *uuid, *path;
    gboolean usb, ready, writable, personal;
} TuItem;

typedef struct {
    guint64 id, revision;
    const char *device, *name, *uuid, *path;
    gboolean usb, ready, writable, personal;
} ItemInfo;

TuItem* item_new(Kind kind, TuMonitor* monitor, TuItem* parent, const ItemInfo* info);
gboolean item_matches(TuItem* item, TuItem* parent, const ItemInfo* info);
/// Returns strong references to the current children. Caller frees the list.
GList* item_children(TuItem* item);
/// Return the first child's strong reference without enumerating siblings.
TuItem* item_first_child(TuItem* item);
gboolean item_current(TuItem* item);
/// Main-context refresh after a confirmed operation, before reporting success.
gboolean monitor_refresh(TuMonitor* monitor);
/// Interactive requests use the existing same-UID agent and scoped media ticket.
void media_begin(TuItem* item, guint flags, GCancellable*, GAsyncReadyCallback, gpointer);
