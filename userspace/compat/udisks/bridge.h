// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once

#include "interfaces.h"
#include <tunix/device_manager.h>
#include <tunix/hardware_info.h>
#include <tunix/mount.h>

#define BUS "org.freedesktop.UDisks2"
#define ROOT "/org/freedesktop/UDisks2"
#define MANAGER ROOT "/Manager"
#define AGENT "org.tunix.Media1"
#define FAILURE BUS ".Error."

typedef struct tunix_device_record Record;
typedef struct tunix_mount_record Mount;

/** Refresh mount properties for the bridge's namespace in one snapshot.
 * Returns the namespace rows for source (caller frees the array), including
 * aliases. NULL means the state is unknown. */
GArray* mounts_for(const char* source);
const char* filesystem(const Record* record);
void media_init(TuMedia* media);
void media_bind(TuFilesystem* fs, guint64 id);
void media_removed(guint64 id);
