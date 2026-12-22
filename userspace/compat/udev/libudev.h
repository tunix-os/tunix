// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

/** @file
 * Source-compatible discovery subset of libudev. The native device tree is
 * the sole data source. Syspaths are opaque lookup keys, not a mounted sysfs.
 * Object strings and parents are borrowed until the owner is released.
 * Use one thread at a time per object, including filter and list operations.
 */
#pragma once
#include <sys/types.h>
#include <sys/sysmacros.h>

#ifdef __cplusplus
extern "C" {
#endif

struct udev;
struct udev_device;
struct udev_enumerate;
struct udev_list_entry;
struct udev_monitor;

struct udev* udev_new(void);
struct udev* udev_ref(struct udev*);
struct udev* udev_unref(struct udev*);
void* udev_get_userdata(struct udev*);
void udev_set_userdata(struct udev*, void*);

#define udev_list_entry_foreach(it, first)                                                         \
    for ((it) = (first); (it); (it) = udev_list_entry_get_next(it))
struct udev_list_entry* udev_list_entry_get_next(struct udev_list_entry*);
struct udev_list_entry* udev_list_entry_get_by_name(struct udev_list_entry*, const char*);
const char* udev_list_entry_get_name(struct udev_list_entry*);
const char* udev_list_entry_get_value(struct udev_list_entry*);

/** Lookups return owned observations. A removed device cannot be
 * reopened by its old syspath or device number. */
struct udev_device* udev_device_new_from_syspath(struct udev*, const char*);
struct udev_device* udev_device_new_from_devnum(struct udev*, char, dev_t);
struct udev_device* udev_device_new_from_subsystem_sysname(struct udev*, const char*, const char*);
struct udev_device* udev_device_new_from_device_id(struct udev*, const char*);
struct udev_device* udev_device_ref(struct udev_device*);
struct udev_device* udev_device_unref(struct udev_device*);
struct udev* udev_device_get_udev(struct udev_device*);
struct udev_device* udev_device_get_parent(struct udev_device*);
struct udev_device* udev_device_get_parent_with_subsystem_devtype(struct udev_device*, const char*,
                                                                  const char*);
const char* udev_device_get_syspath(struct udev_device*);
const char* udev_device_get_devpath(struct udev_device*);
const char* udev_device_get_subsystem(struct udev_device*);
const char* udev_device_get_devtype(struct udev_device*);
const char* udev_device_get_sysname(struct udev_device*);
const char* udev_device_get_sysnum(struct udev_device*);
const char* udev_device_get_devnode(struct udev_device*);
const char* udev_device_get_driver(struct udev_device*);
dev_t udev_device_get_devnum(struct udev_device*);
const char* udev_device_get_action(struct udev_device*);
unsigned long long udev_device_get_seqnum(struct udev_device*);
int udev_device_get_is_initialized(struct udev_device*);
struct udev_list_entry* udev_device_get_properties_list_entry(struct udev_device*);
struct udev_list_entry* udev_device_get_devlinks_list_entry(struct udev_device*);
struct udev_list_entry* udev_device_get_sysattr_list_entry(struct udev_device*);
const char* udev_device_get_property_value(struct udev_device*, const char*);
const char* udev_device_get_sysattr_value(struct udev_device*, const char*);
/** Metadata is read-only. Returns -EROFS. */
int udev_device_set_sysattr_value(struct udev_device*, const char*, const char*);

struct udev_enumerate* udev_enumerate_new(struct udev*);
struct udev_enumerate* udev_enumerate_ref(struct udev_enumerate*);
struct udev_enumerate* udev_enumerate_unref(struct udev_enumerate*);
struct udev* udev_enumerate_get_udev(struct udev_enumerate*);
int udev_enumerate_add_match_subsystem(struct udev_enumerate*, const char*);
int udev_enumerate_add_nomatch_subsystem(struct udev_enumerate*, const char*);
int udev_enumerate_add_match_sysname(struct udev_enumerate*, const char*);
int udev_enumerate_add_match_property(struct udev_enumerate*, const char*, const char*);
int udev_enumerate_add_match_sysattr(struct udev_enumerate*, const char*, const char*);
int udev_enumerate_add_nomatch_sysattr(struct udev_enumerate*, const char*, const char*);
int udev_enumerate_add_match_parent(struct udev_enumerate*, struct udev_device*);
int udev_enumerate_add_match_is_initialized(struct udev_enumerate*);
/** Rebuild a consistent list or return negative errno and retain the previous one. */
int udev_enumerate_scan_devices(struct udev_enumerate*);
struct udev_list_entry* udev_enumerate_get_list_entry(struct udev_enumerate*);

/** Both "kernel" and "udev" select the Tunix lifecycle journal. */
struct udev_monitor* udev_monitor_new_from_netlink(struct udev*, const char*);
struct udev_monitor* udev_monitor_ref(struct udev_monitor*);
struct udev_monitor* udev_monitor_unref(struct udev_monitor*);
struct udev* udev_monitor_get_udev(struct udev_monitor*);
int udev_monitor_enable_receiving(struct udev_monitor*);
int udev_monitor_get_fd(struct udev_monitor*);
int udev_monitor_filter_add_match_subsystem_devtype(struct udev_monitor*, const char*, const char*);
int udev_monitor_filter_remove(struct udev_monitor*);
int udev_monitor_filter_update(struct udev_monitor*);
/** Returns one owned event. Drain until NULL/EAGAIN. ENOBUFS indicates a
 * journal overrun, requiring fresh enumeration before handling later events. */
struct udev_device* udev_monitor_receive_device(struct udev_monitor*);

#ifdef __cplusplus
}
#endif
