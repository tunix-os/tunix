// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

// This ordinary application has no compositor connection. The harness can
// only approve via the real keyboard after a visible modal frame.
#include <gio/gio.h>
#include <gio/gdesktopappinfo.h>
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
#define CHECK(condition)                                                                           \
    do {                                                                                           \
        if (!(condition)) {                                                                        \
            fprintf(stderr, "media check at %d: %s (%d)\n", __LINE__, #condition, errno);          \
            exit(1);                                                                               \
        }                                                                                          \
    } while (0)

static GDBusConnection* bus;
static struct udev* udev;
static struct udev_monitor* watch;

static void mark(int step, const char* message) {
    printf("\033[48;2;18;201;%dm                    \033[0m %s\n", step, message);
    fflush(stdout);
}

static struct udev_device* wait_event(const char* action) {
    struct pollfd pfd = {.fd = udev_monitor_get_fd(watch), .events = POLLIN};
    for (;;) {
        CHECK(poll(&pfd, 1, 30000) == 1);
        struct udev_device* d = udev_monitor_receive_device(watch);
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

static void inventory(const char* path, gboolean present, const char* point) {
    for (int retry = 0; retry < 350; ++retry) {
        g_autoptr(GError) error = NULL;
        g_autoptr(GVariant) reply = g_dbus_connection_call_sync(
            bus, BUS, ROOT, "org.freedesktop.DBus.ObjectManager", "GetManagedObjects", NULL,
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
                const char* name;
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

static void operation(const char* path, const char* mode, const char* failure, const char* target) {
    GVariantBuilder options;
    g_variant_builder_init(&options, G_VARIANT_TYPE_VARDICT);
    if (mode)
        g_variant_builder_add(&options, "{sv}", "options", g_variant_new_string(mode));
    g_autoptr(GError) error = NULL;
    g_autoptr(GVariant) result = g_dbus_connection_call_sync(
        bus, BUS, path, BUS ".Filesystem", mode ? "Mount" : "Unmount",
        g_variant_new("(a{sv})", &options), NULL, 0, 26000, NULL, &error);
    g_autofree char* code = error ? g_dbus_error_get_remote_error(error) : NULL;
    if (failure && code && g_str_has_suffix(code, failure))
        return;
    if (error)
        fprintf(stderr, "Media request: %s\n", error->message);
    CHECK(!failure && result);
    if (mode) {
        const char* actual;
        g_variant_get(result, "(&s)", &actual);
        CHECK(!strcmp(actual, target));
    }
    inventory(path, TRUE, target);
}

static void enumerate(struct udev_device* d) {
    struct udev_enumerate* list = udev_enumerate_new(udev);
    CHECK(list && !udev_enumerate_add_match_subsystem(list, "block"));
    CHECK(!udev_enumerate_add_match_property(list, "ID_FS_TYPE", "ext4"));
    CHECK(!udev_enumerate_add_match_parent(list, udev_device_get_parent(d)));
    CHECK(!udev_enumerate_scan_devices(list));
    struct udev_list_entry* item = udev_enumerate_get_list_entry(list);
    CHECK(item && !udev_list_entry_get_next(item));
    CHECK(!strcmp(udev_list_entry_get_name(item), udev_device_get_syspath(d)));
    struct udev_device* found = udev_device_new_from_syspath(udev, udev_list_entry_get_name(item));
    CHECK(found && udev_device_get_devnum(found) == udev_device_get_devnum(d));
    CHECK(!strcmp(udev_device_get_property_value(found, "ID_BUS"), "usb"));
    CHECK(!strcmp(udev_device_get_property_value(found, "ID_FS_TYPE"), "ext4"));
    CHECK(udev_device_get_property_value(found, "ID_FS_UUID"));
    CHECK(udev_device_get_parent_with_subsystem_devtype(found, "block", "disk"));
    CHECK(udev_device_get_devlinks_list_entry(found));
    struct stat stat;
    CHECK(!lstat(udev_device_get_devnode(found), &stat) &&
          stat.st_rdev == udev_device_get_devnum(d));
    udev_device_unref(found);
    udev_enumerate_unref(list);
}

static void denied(guint64 id) {
    const char* scope = getenv("TUNIX_STORAGE_FD");
    CHECK(scope);
    struct tunix_storage_service_request r = {
        .operation = TU_STORAGE_BROKER_OPEN,
        .kind = TU_STORAGE_BROKER_MEDIA,
        .device = id,
        .access = TU_STORAGE_READ,
    };
    struct tunix_storage_service_reply reply;
    int fd;
    CHECK(!tunix_storage_service_call(atoi(scope), &r, &reply, -1, &fd));
    CHECK(fd == -1 && reply.error == EPERM);
    struct tunix_mount_request mount = {
        .version = TU_MOUNT_VERSION,
        .bytes = sizeof mount,
        .operation = TU_MOUNT_MEDIA,
        .handle = 0,
    };
    CHECK(tunix_mount_control(&mount) == -1);
}

// Match the actual devfs alias, never the order in which devices arrived.
// The GIO application sees only client APIs and system bus policy.
static GVolumeMonitor* volumes;
static unsigned added, retired;

static void counted(GVolumeMonitor* monitor, GVolume* volume, gpointer counter) {
    (void)monitor;
    (void)volume;
    ++*(unsigned*)counter;
}

static GVolume* gio_volume(struct udev_device* device) {
    const char* name = udev_device_get_devnode(device);
    CHECK(name);
    for (int i = 0; i < 200; ++i) {
        while (g_main_context_iteration(NULL, FALSE))
            ;
        GList* list = g_volume_monitor_get_volumes(volumes);
        GVolume* match = NULL;
        for (GList* p = list; p; p = p->next) {
            g_autofree char* path =
                g_volume_get_identifier(p->data, G_VOLUME_IDENTIFIER_KIND_UNIX_DEVICE);
            if (!g_strcmp0(path, name))
                match = g_object_ref(p->data);
        }
        g_list_free_full(list, g_object_unref);
        if (match) {
            g_autoptr(GDrive) drive = g_volume_get_drive(match);
            CHECK(drive && g_drive_is_removable(drive) && g_drive_has_media(drive));
            CHECK(!g_volume_should_automount(match) && g_volume_can_mount(match));
            return match;
        }
        usleep(10000);
    }
    CHECK(0);
    return NULL;
}

static void finished(GObject* object, GAsyncResult* result, gpointer data) {
    (void)object;
    *(GAsyncResult**)data = g_object_ref(result);
}

static void gio_operation(GVolume* volume, gboolean unmount, int failure, const char* target) {
    g_autoptr(GError) error = NULL;
    g_autoptr(GAsyncResult) result = NULL;
    g_autoptr(GMount) before = g_volume_get_mount(volume);
    if (unmount) {
        CHECK(before && g_mount_can_unmount(before));
        g_mount_unmount_with_operation(before, G_MOUNT_UNMOUNT_NONE, NULL, NULL, finished, &result);
    } else {
        CHECK(!before && g_volume_can_mount(volume));
        g_volume_mount(volume, G_MOUNT_MOUNT_NONE, NULL, NULL, finished, &result);
    }
    while (!result)
        g_main_context_iteration(NULL, TRUE);
    gboolean ok = unmount ? g_mount_unmount_with_operation_finish(before, result, &error)
                          : g_volume_mount_finish(volume, result, &error);
    if (failure) {
        CHECK(!ok && g_error_matches(error, G_IO_ERROR, failure));
        return;
    }
    if (error)
        fprintf(stderr, "GIO media operation: %s\n", error->message);
    CHECK(ok);
    g_autoptr(GMount) after = g_volume_get_mount(volume);
    if (unmount) {
        CHECK(!after && !g_mount_can_unmount(before));
    } else {
        CHECK(after && g_mount_can_unmount(after) && !g_volume_can_mount(volume));
        g_autoptr(GFile) root = g_mount_get_root(after);
        g_autofree char* path = g_file_get_path(root);
        CHECK(!g_strcmp0(path, target));
        g_autoptr(GAsyncResult) lookup = NULL;
        g_file_find_enclosing_mount_async(root, G_PRIORITY_DEFAULT, NULL, finished, &lookup);
        while (!lookup)
            g_main_context_iteration(NULL, TRUE);
        g_autoptr(GMount) enclosing = g_file_find_enclosing_mount_finish(root, lookup, &error);
        CHECK(!error && enclosing == after && g_mount_can_unmount(enclosing));
    }
}

// Run in the actual login context. The SDK smoke test has its own private
// session, so it cannot catch a missing service search path in startwayland.
static void desktop_session(void) {
    CHECK(!g_strcmp0(g_getenv("XDG_CURRENT_DESKTOP"), "TVVT"));
    CHECK(!g_strcmp0(G_OBJECT_TYPE_NAME(g_vfs_get_default()), "GDaemonVfs"));
    const char* download = g_get_user_special_dir(G_USER_DIRECTORY_DOWNLOAD);
    CHECK(download && g_file_test(download, G_FILE_TEST_IS_DIR));
    g_autoptr(GSettings) prefs = g_settings_new("org.gnome.desktop.interface");
    CHECK(g_settings_set_boolean(prefs, "clock-show-weekday", TRUE));
    g_settings_sync();
    CHECK(g_settings_get_boolean(prefs, "clock-show-weekday"));
    g_settings_reset(prefs, "clock-show-weekday");
    g_settings_sync();

    g_autofree char* path = g_build_filename(download, "gv session $HOME 100%.txt", NULL);
    CHECK(g_file_set_contents(path, "Tunix", 5, NULL));
    g_autoptr(GFile) file = g_file_new_for_path(path);
    CHECK(g_file_set_attribute_string(file, "metadata::annotation", "tvvt", 0, NULL, NULL));
    g_autoptr(GFileInfo) info = g_file_query_info(file, "metadata::annotation", 0, NULL, NULL);
    CHECK(info &&
          !g_strcmp0(g_file_info_get_attribute_string(info, "metadata::annotation"), "tvvt"));

    // A real unprivileged login must be able to attach the projection in
    // its own runtime directory. Seeing the empty mountpoint is insufficient.
    const char* runtime = g_get_user_runtime_dir();
    g_autofree char* projection = g_build_filename(runtime, "gvfs", NULL);
    struct stat parent, mounted;
    CHECK(getuid() != 0 && stat(runtime, &parent) == 0 && parent.st_uid == getuid());
    gboolean projected = FALSE;
    for (unsigned i = 0; i < 500 && !projected; ++i) {
        projected = !stat(projection, &mounted) && mounted.st_dev != parent.st_dev;
        if (!projected)
            g_usleep(10000);
    }
    CHECK(projected && S_ISDIR(mounted.st_mode) && mounted.st_uid == getuid());

    // Exercise the Terminal=true desktop entry path under the actual compositor.
    // The process in the new PTY checks its terminal and the literal argument.
    g_autoptr(GKeyFile) entry = g_key_file_new();
    CHECK(g_key_file_load_from_data(entry,
                                    "[Desktop Entry]\nType=Application\nName=PTY probe\n"
                                    "Exec=dbus-media-probe --pty %f\nTerminal=true\n",
                                    -1, G_KEY_FILE_NONE, NULL));
    g_autoptr(GDesktopAppInfo) app = g_desktop_app_info_new_from_keyfile(entry);
    GList files = {.data = file};
    CHECK(app && g_app_info_launch(G_APP_INFO(app), &files, NULL, NULL));
    gboolean seen = FALSE;
    for (int i = 0; i < 500 && !seen; ++i) {
        g_autofree char* response = NULL;
        seen = g_file_get_contents(path, &response, NULL, NULL) && !strcmp(response, "PTY");
        if (!seen)
            g_usleep(10000);
    }
    CHECK(seen);
    CHECK(g_file_delete(file, NULL, NULL));
}

// The independent gvfsd-computer process receives the same device and
// topology notifications as this application. Their dispatch may race.
static void computer_entry(struct udev_device* d, gboolean present, const char* path) {
    const char* node = udev_device_get_devnode(d);
    g_autoptr(GFile) computer = g_file_new_for_uri("computer:///");
    g_autofree char* uri = path ? g_filename_to_uri(path, NULL, NULL) : NULL;
    gint64 deadline = g_get_monotonic_time() + 5000000;
    do {
        while (g_main_context_iteration(NULL, FALSE))
            ;
        g_autoptr(GFileEnumerator) rows =
            g_file_enumerate_children(computer, "standard::target-uri,mountable::*", 0, NULL, NULL);
        CHECK(rows);
        gboolean found = FALSE;
        g_autoptr(GError) error = NULL;
        GFileInfo* info;
        while ((info = g_file_enumerator_next_file(rows, NULL, &error))) {
            const char* name =
                g_file_info_get_attribute_string(info, G_FILE_ATTRIBUTE_MOUNTABLE_UNIX_DEVICE_FILE);
            if (!g_strcmp0(name, node)) {
                found = TRUE;
                const char* target =
                    g_file_info_get_attribute_string(info, G_FILE_ATTRIBUTE_STANDARD_TARGET_URI);
                const char* flag = path ? G_FILE_ATTRIBUTE_MOUNTABLE_CAN_UNMOUNT
                                        : G_FILE_ATTRIBUTE_MOUNTABLE_CAN_MOUNT;
                gboolean match = present && !g_strcmp0(uri, target) &&
                                 g_file_info_get_attribute_boolean(info, flag);
                g_object_unref(info);
                if (match)
                    return;
                break;
            }
            g_object_unref(info);
        }
        CHECK(!error);
        if (!found && !present)
            return;
        g_usleep(10000);
    } while (g_get_monotonic_time() < deadline);
    CHECK(0);
}

int main(int argc, char** argv) {
    CHECK(getuid() >= 1000);
    if (argc == 3 && !strcmp(argv[1], "--pty")) {
        CHECK(isatty(STDIN_FILENO) && isatty(STDOUT_FILENO));
        CHECK(!g_strcmp0(g_getenv("TERM"), "xterm-256color"));
        g_autofree char* path = g_build_filename(g_get_user_special_dir(G_USER_DIRECTORY_DOWNLOAD),
                                                 "gv session $HOME 100%.txt", NULL);
        CHECK(!strcmp(argv[2], path) && g_file_set_contents(path, "PTY", 3, NULL));
        return 0;
    }
    CHECK(argc == 1);
    desktop_session();
    udev = udev_new();
    watch = udev_monitor_new_from_netlink(udev, "udev");
    CHECK(watch && !udev_monitor_filter_add_match_subsystem_devtype(watch, "block", "partition"));
    CHECK(!udev_monitor_enable_receiving(watch));
    bus = g_bus_get_sync(G_BUS_TYPE_SYSTEM, NULL, NULL);
    CHECK(bus);
    inventory(ROOT "/missing", FALSE, NULL);
    volumes = g_volume_monitor_get();
    g_signal_connect(volumes, "volume-added", G_CALLBACK(counted), &added);
    g_signal_connect(volumes, "volume-removed", G_CALLBACK(counted), &retired);
    mark(150, "Watching removable media");
    struct udev_device* d = wait_event("add");
    guint64 id = udev_device_get_devnum(d);
    g_autofree char* path = g_strdup_printf(ROOT "/block_devices/tunix_%" G_GUINT64_FORMAT, id);
    g_autofree char* target = g_strdup_printf("/run/media/%u/%" G_GUINT64_FORMAT, getuid(), id);
    g_autofree char* file = g_strdup_printf("%s/check/proof", target);
    inventory(path, TRUE, NULL);
    enumerate(d);
    g_autoptr(GVolume) volume = gio_volume(d);
    CHECK(added);
    computer_entry(d, TRUE, NULL);
    denied(id);
    operation(path, "suid", ".NotSupported", NULL);
    mark(151, "Requesting permission");
    gio_operation(volume, FALSE, G_IO_ERROR_CANCELLED, NULL);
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
    gio_operation(volume, FALSE, 0, target);
    inventory(path, TRUE, target);
    computer_entry(d, TRUE, target);
    int fd = open(file, O_CREAT | O_RDWR, 0600);
    CHECK(fd >= 0 && write(fd, "complete\n", 9) == 9);
    mark(155, "Testing busy detach");
    gio_operation(volume, TRUE, G_IO_ERROR_BUSY, NULL);
    CHECK(!close(fd));
    mark(156, "Requesting clean detach");
    gio_operation(volume, TRUE, 0, NULL);
    inventory(path, TRUE, NULL);
    mark(157, "Detached");
    struct udev_device* removed = wait_event("remove");
    CHECK(udev_device_get_devnum(removed) == id);
    udev_device_unref(removed);
    CHECK(!udev_device_new_from_syspath(udev, udev_device_get_syspath(d)));
    inventory(path, FALSE, NULL);
    while (g_main_context_iteration(NULL, FALSE))
        ;
    CHECK(retired && !g_volume_can_mount(volume));
    computer_entry(d, FALSE, NULL);
    mark(158, "Old object retired");
    struct udev_device* fresh = wait_event("add");
    CHECK(udev_device_get_devnum(fresh) != id);
    CHECK(!udev_device_new_from_devnum(udev, 'b', id));
    inventory(path, FALSE, NULL);
    enumerate(fresh);
    g_autofree char* fresh_path = g_strdup_printf(ROOT "/block_devices/tunix_%" G_GUINT64_FORMAT,
                                                  (guint64)udev_device_get_devnum(fresh));
    inventory(fresh_path, TRUE, NULL);
    g_autoptr(GVolume) replacement = gio_volume(fresh);
    CHECK(added >= 2 && replacement != volume && !g_volume_can_mount(volume));
    mark(159, "Disconnect the new volume during approval");
    gio_operation(replacement, FALSE, G_IO_ERROR_CANCELLED, NULL);
    removed = wait_event("remove");
    CHECK(udev_device_get_devnum(removed) == udev_device_get_devnum(fresh));
    inventory(fresh_path, FALSE, NULL);
    udev_device_unref(removed);
    udev_device_unref(d);
    udev_device_unref(fresh);
    udev_monitor_unref(watch);
    udev_unref(udev);
    g_object_unref(bus);
    g_object_unref(volumes);
    mark(160, "Media checks passed");
}
