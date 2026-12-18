// SPDX-License-Identifier: GPL-2.0-or-later
// This ordinary application has no compositor connection. The harness can
// only approve via the real keyboard after a visible modal frame.
#include <gio/gio.h>
#include <libudev.h>
#include <tunix/mount.h>
#include <tunix/storage_service.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>

#define BUS "org.freedesktop.UDisks2"
#define ROOT "/org/freedesktop/UDisks2"
#define CHECK(condition) do { if (!(condition)) { \
    fprintf(stderr, "media check at %d: %s (%d)\n", __LINE__, #condition, errno); \
    exit(1); } } while (0)

static GDBusConnection *bus;
static struct udev *udev;
static struct udev_monitor *watch;

static void mark(int step, const char *message) {
    printf("\033[48;2;18;201;%dm                    \033[0m %s\n", step, message);
    fflush(stdout);
}

static struct udev_device *wait_event(const char *action) {
    struct pollfd pfd = {.fd = udev_monitor_get_fd(watch), .events = POLLIN};
    for (;;) {
        CHECK(poll(&pfd, 1, 30000) == 1);
        struct udev_device *d = udev_monitor_receive_device(watch);
        if (!d) {
            CHECK(errno == EAGAIN);
            continue;
        }
        CHECK(!strcmp(udev_device_get_devtype(d), "partition"));
        if (!strcmp(udev_device_get_action(d), action))
            return d;
        udev_device_unref(d);
    }
}

static void inventory(const char *path, gboolean present, const char *point) {
    for (int retry = 0; retry < 350; ++retry) {
        g_autoptr(GError) error = NULL;
        g_autoptr(GVariant) reply = g_dbus_connection_call_sync(bus, BUS, ROOT,
            "org.freedesktop.DBus.ObjectManager", "GetManagedObjects", NULL,
            G_VARIANT_TYPE("(a{oa{sa{sv}}})"), 0, 3000, NULL, &error);
        if (!reply && !retry)
            fprintf(stderr, "ObjectManager: %s\n", error->message);
        if (reply) {
            g_autoptr(GVariant) objects = g_variant_get_child_value(reply, 0);
            g_autoptr(GVariant) obj = g_variant_lookup_value(objects, path, NULL);
            CHECK(g_variant_n_children(objects) > 1);
            if (!present && !obj)
                return;
            if (present && obj) {
                g_autoptr(GVariant) block = g_variant_lookup_value(obj, BUS ".Block", NULL);
                g_autoptr(GVariant) fs = g_variant_lookup_value(obj, BUS ".Filesystem", NULL);
                const char *name;
                CHECK(block && fs && g_variant_lookup(block, "IdType", "&s", &name));
                CHECK(!strcmp(name, "ext4"));
                g_auto(GStrv) mounts = NULL;
                CHECK(g_variant_lookup(fs, "MountPoints", "^aay", &mounts));
                if (point ? mounts[0] && !strcmp(mounts[0], point) : !mounts[0])
                    return;
            }
        }
        usleep(30000);
    }
    CHECK(0);
}

static void operation(const char *path, const char *mode, const char *failure, const char *target) {
    GVariantBuilder options;
    g_variant_builder_init(&options, G_VARIANT_TYPE_VARDICT);
    if (mode)
        g_variant_builder_add(&options, "{sv}", "options", g_variant_new_string(mode));
    g_autoptr(GError) error = NULL;
    g_autoptr(GVariant) result = g_dbus_connection_call_sync(bus, BUS, path, BUS ".Filesystem",
            mode ? "Mount" : "Unmount", g_variant_new("(a{sv})", &options),
            NULL, 0, 26000, NULL, &error);
    g_autofree char *code = error ? g_dbus_error_get_remote_error(error) : NULL;
    if (failure && code && g_str_has_suffix(code, failure))
        return;
    if (error)
        fprintf(stderr, "Media request: %s\n", error->message);
    CHECK(!failure && result);
    if (mode) {
        const char *actual;
        g_variant_get(result, "(&s)", &actual);
        CHECK(!strcmp(actual, target));
    }
    inventory(path, TRUE, target);
}

static void enumerate(struct udev_device *d) {
    struct udev_enumerate *list = udev_enumerate_new(udev);
    CHECK(list && !udev_enumerate_add_match_subsystem(list, "block"));
    CHECK(!udev_enumerate_add_match_property(list, "ID_FS_TYPE", "ext4"));
    CHECK(!udev_enumerate_add_match_parent(list, udev_device_get_parent(d)));
    CHECK(!udev_enumerate_scan_devices(list));
    struct udev_list_entry *item = udev_enumerate_get_list_entry(list);
    CHECK(item && !udev_list_entry_get_next(item));
    CHECK(!strcmp(udev_list_entry_get_name(item), udev_device_get_syspath(d)));
    struct udev_device *found = udev_device_new_from_syspath(udev, udev_list_entry_get_name(item));
    CHECK(found && udev_device_get_devnum(found) == udev_device_get_devnum(d));
    CHECK(!strcmp(udev_device_get_property_value(found, "ID_BUS"), "usb"));
    CHECK(!strcmp(udev_device_get_property_value(found, "ID_FS_TYPE"), "ext4"));
    CHECK(udev_device_get_property_value(found, "ID_FS_UUID"));
    CHECK(udev_device_get_parent_with_subsystem_devtype(found, "block", "disk"));
    CHECK(udev_device_get_devlinks_list_entry(found));
    struct stat stat;
    CHECK(!lstat(udev_device_get_devnode(found), &stat) && stat.st_rdev == udev_device_get_devnum(d));
    udev_device_unref(found);
    udev_enumerate_unref(list);
}

static void denied(guint64 id) {
    const char *scope = getenv("TUNIX_STORAGE_FD");
    CHECK(scope);
    struct tunix_storage_service_request r = {
        .operation = TU_STORAGE_BROKER_OPEN, .kind = TU_STORAGE_BROKER_MEDIA,
        .device = id, .access = TU_STORAGE_READ,
    };
    struct tunix_storage_service_reply reply;
    int fd;
    CHECK(!tunix_storage_service_call(atoi(scope), &r, &reply, -1, &fd));
    CHECK(fd == -1 && reply.error == EPERM);
    struct tunix_mount_request mount = {
        .version = TU_MOUNT_VERSION, .bytes = sizeof mount, .operation = TU_MOUNT_MEDIA, .handle = 0,
    };
    CHECK(tunix_mount_control(&mount) == -1);
}

int main(void) {
    CHECK(getuid() >= 1000);
    udev = udev_new();
    watch = udev_monitor_new_from_netlink(udev, "udev");
    CHECK(watch && !udev_monitor_filter_add_match_subsystem_devtype(watch, "block", "partition"));
    CHECK(!udev_monitor_enable_receiving(watch));
    bus = g_bus_get_sync(G_BUS_TYPE_SYSTEM, NULL, NULL);
    CHECK(bus);
    inventory(ROOT "/missing", FALSE, NULL);
    mark(150, "Watching removable media");
    struct udev_device *d = wait_event("add");
    guint64 id = udev_device_get_devnum(d);
    g_autofree char *path = g_strdup_printf(ROOT "/block_devices/tunix_%" G_GUINT64_FORMAT, id);
    g_autofree char *target = g_strdup_printf("/run/media/%u/%" G_GUINT64_FORMAT, getuid(), id);
    g_autofree char *file = g_strdup_printf("%s/check/proof", target);
    inventory(path, TRUE, NULL);
    enumerate(d);
    denied(id);
    operation(path, "suid", ".NotSupported", NULL);
    mark(151, "Requesting permission");
    operation(path, "ro", ".NotAuthorizedDismissed", NULL);
    // A ticket names one numerical leaf, never an application-chosen
    // directory. Even genuine physical approval may not follow a symlink.
    CHECK(!symlink(getenv("HOME"), target));
    mark(161, "Checking protected mount target");
    operation(path, "ro", ".NotAuthorized", NULL);
    CHECK(!unlink(target));
    inventory(path, TRUE, NULL);
    mark(152, "Denied. Mount from the dashboard");
    inventory(path, TRUE, target);
    CHECK(open(file, O_CREAT | O_RDWR, 0600) == -1 && errno == EROFS);
    mark(153, "Read-only mount confirmed");
    operation(path, NULL, NULL, NULL);
    mark(154, "Requesting write access");
    operation(path, "rw", NULL, target);
    int fd = open(file, O_CREAT | O_RDWR, 0600);
    CHECK(fd >= 0 && write(fd, "complete\n", 9) == 9);
    mark(155, "Testing busy detach");
    operation(path, NULL, ".DeviceBusy", NULL);
    CHECK(!close(fd));
    mark(156, "Requesting clean detach");
    operation(path, NULL, NULL, NULL);
    mark(157, "Detached");
    struct udev_device *removed = wait_event("remove");
    CHECK(udev_device_get_devnum(removed) == id);
    udev_device_unref(removed);
    CHECK(!udev_device_new_from_syspath(udev, udev_device_get_syspath(d)));
    inventory(path, FALSE, NULL);
    mark(158, "Old object retired");
    struct udev_device *fresh = wait_event("add");
    CHECK(udev_device_get_devnum(fresh) != id);
    CHECK(!udev_device_new_from_devnum(udev, 'b', id));
    inventory(path, FALSE, NULL);
    enumerate(fresh);
    g_autofree char *fresh_path = g_strdup_printf(ROOT "/block_devices/tunix_%" G_GUINT64_FORMAT,
                                                  (guint64)udev_device_get_devnum(fresh));
    inventory(fresh_path, TRUE, NULL);
    mark(159, "Disconnect the new volume during approval");
    operation(fresh_path, "rw", ".Cancelled", NULL);
    removed = wait_event("remove");
    CHECK(udev_device_get_devnum(removed) == udev_device_get_devnum(fresh));
    inventory(fresh_path, FALSE, NULL);
    udev_device_unref(removed);
    udev_device_unref(d);
    udev_device_unref(fresh);
    udev_monitor_unref(watch);
    udev_unref(udev);
    g_object_unref(bus);
    mark(160, "Media checks passed");
}
