// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

// Runs in a disposable login home. Mount tests alone need administration.
#include <errno.h>
#include <fcntl.h>
#include <gio/gdesktopappinfo.h>
#include <gio/gio.h>
#include <gio/gunixmounts.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/xattr.h>
#include <tunix/mount.h>
#include <tunix/mount_namespace.h>
#include <unistd.h>

#define CHECK(expr)                                                                                \
    do {                                                                                           \
        if (!(expr)) {                                                                             \
            fprintf(stderr, "GVfs failure at %d: %s errno=%d\n", __LINE__, #expr, errno);          \
            exit(1);                                                                               \
        }                                                                                          \
    } while (0)

void prepare_archives(void);

static void events(void) {
    while (g_main_context_iteration(NULL, FALSE))
        ;
}

static void await(unsigned* counter) {
    gint64 deadline = g_get_monotonic_time() + 5000000;
    while (!*counter && g_get_monotonic_time() < deadline) {
        events();
        g_usleep(1000);
    }
    CHECK(*counter);
}

static void mounts_changed(GUnixMountMonitor* monitor, gpointer data) {
    (void)monitor;
    ++*(unsigned*)data;
}

static void changed(GVolumeMonitor* monitor, GMount* mount, gpointer data) {
    (void)monitor;
    g_autoptr(GFile) root = g_mount_get_root(mount);
    g_autofree char* path = g_file_get_path(root);
    if (!g_strcmp0(path, "/tmp/gv-volume"))
        ++*(unsigned*)data;
}

static int topology(guint op) {
    struct tunix_mount_request r = {
        .version = TU_MOUNT_VERSION, .bytes = sizeof r, .operation = op, .handle = -1};
    if (op == TU_MOUNT_OPEN) {
        r.rights = TU_MOUNT_RIGHTS;
        r.allowed_options = TU_MOUNT_OPTIONS;
        strcpy(r.target, "/");
    }
    int fd = tunix_mount_control(&r);
    CHECK(fd >= 0);
    return fd;
}

static void attach(int authority, const char* target, gboolean add) {
    struct tunix_mount_request r = {.version = TU_MOUNT_VERSION,
                                    .bytes = sizeof r,
                                    .operation = add ? TU_MOUNT_ADD : TU_MOUNT_REMOVE,
                                    .handle = authority};
    strcpy(r.target, target);
    if (add) {
        strcpy(r.source, "disk1p1");
        strcpy(r.type, "fat32");
    }
    CHECK(!tunix_mount_control(&r));
}

static void topology_checks(void) {
    CHECK(!mkdir("/tmp/gv-volume", 0700));
    int watch = topology(TU_MOUNT_WATCH);
    CHECK((fcntl(watch, F_GETFD) & FD_CLOEXEC) && (fcntl(watch, F_GETFL) & O_NONBLOCK));
    struct pollfd p = {.fd = watch, .events = POLLIN};
    uint64_t revision, first;
    CHECK(!poll(&p, 1, 0));
    CHECK(read(watch, &first, sizeof first) < 0 && errno == EAGAIN);

    // A private mount and its retirement must not wake the inherited watch.
    int original = tunix_namespace_open(TU_NS_RIGHTS);
    int copy = tunix_namespace_clone(TU_NS_CURRENT, TU_NS_ISOLATE);
    CHECK(original >= 0 && copy >= 0 && !tunix_namespace_enter(copy));
    int clone_watch = topology(TU_MOUNT_WATCH);
    int admin = topology(TU_MOUNT_OPEN);
    attach(admin, "/tmp/gv-volume", TRUE);
    attach(admin, "/tmp/gv-volume", FALSE);
    CHECK(!poll(&p, 1, 0));
    CHECK(read(clone_watch, &first, 1) < 0 && errno == EINVAL);
    CHECK(read(clone_watch, &first, sizeof first) == sizeof first);
    CHECK(read(clone_watch, &first, sizeof first) < 0 && errno == EAGAIN);
    CHECK(!close(admin) && !close(clone_watch));
    CHECK(!tunix_namespace_enter(original) && !close(copy) && !close(original));

    admin = topology(TU_MOUNT_OPEN);
    unsigned mounted = 0, removed = 0, live = 0, fstab = 0;
    g_autoptr(GUnixMountMonitor) unix_monitor = g_unix_mount_monitor_get();
    g_signal_connect(unix_monitor, "mounts-changed", G_CALLBACK(mounts_changed), &live);
    g_signal_connect(unix_monitor, "mountpoints-changed", G_CALLBACK(mounts_changed), &fstab);
    g_autoptr(GVolumeMonitor) monitor = g_volume_monitor_get();
    g_signal_connect(monitor, "mount-added", G_CALLBACK(changed), &mounted);
    g_signal_connect(monitor, "mount-removed", G_CALLBACK(changed), &removed);
    attach(admin, "/tmp/gv-volume", TRUE);
    CHECK(poll(&p, 1, 0) == 1 && p.revents == POLLIN);
    // A failed copy must not acknowledge the topology change.
    size_t page = (size_t)sysconf(_SC_PAGESIZE);
    void* inaccessible = mmap(NULL, page, PROT_NONE, MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
    CHECK(inaccessible != MAP_FAILED);
    CHECK(read(watch, inaccessible, sizeof first) == -1 && errno == EFAULT);
    CHECK(!munmap(inaccessible, page));
    CHECK(poll(&p, 1, 0) == 1 && p.revents == POLLIN);
    CHECK(read(watch, &first, sizeof first) == sizeof first);
    CHECK(!poll(&p, 1, 0));
    await(&live);
    await(&mounted);
    CHECK(!fstab);
    g_autoptr(GUnixMountEntry) entry = g_unix_mount_entry_at("/tmp/gv-volume", NULL);
    CHECK(entry && !strcmp(g_unix_mount_entry_get_device_path(entry), "disk1p1"));
    g_autoptr(GFile) file = g_file_new_for_path("/tmp/gv-volume/HELLO.TXT");
    g_autoptr(GMount) disk = g_file_find_enclosing_mount(file, NULL, NULL);
    CHECK(disk && !g_mount_can_unmount(disk));
    g_autoptr(GVolume) volume = g_mount_get_volume(disk);
    CHECK(volume && !g_volume_should_automount(volume));
    g_autofree char* uuid = g_volume_get_uuid(volume);
    if (uuid) {
        g_autoptr(GVolume) by_uuid = g_volume_monitor_get_volume_for_uuid(monitor, uuid);
        CHECK(by_uuid);
    }
    live = 0;
    attach(admin, "/tmp/gv-volume", FALSE);
    await(&live);
    await(&removed);
    CHECK(!fstab && !g_unix_mount_entry_at("/tmp/gv-volume", NULL));
    CHECK(read(watch, &revision, sizeof revision) == sizeof revision && revision > first);
    CHECK(!close(watch) && !close(admin) && !rmdir("/tmp/gv-volume"));
    puts("GVfs namespace isolation, revision cursor and mount signals passed");
}

static void computer_changed(GFileMonitor* monitor, GFile* child, GFile* other,
                             GFileMonitorEvent event, gpointer data) {
    (void)monitor;
    (void)other;
    if (event != G_FILE_MONITOR_EVENT_CHANGED && event != G_FILE_MONITOR_EVENT_CREATED &&
        event != G_FILE_MONITOR_EVENT_DELETED)
        return;
    g_autofree char* name = g_file_get_basename(child);
    if (!g_strcmp0(name, "disk1p1.volume"))
        ++*(unsigned*)data;
}

static void check_destination(GFile* entry, const char* uri) {
    g_autoptr(GFileInfo) info =
        g_file_query_info(entry, "standard::target-uri,mountable::*", 0, NULL, NULL);
    CHECK(info && !g_strcmp0(g_file_info_get_attribute_string(
                                 info, G_FILE_ATTRIBUTE_MOUNTABLE_UNIX_DEVICE_FILE),
                             "/dev/disk1p1"));
    CHECK(!g_strcmp0(g_file_info_get_attribute_string(info, G_FILE_ATTRIBUTE_STANDARD_TARGET_URI),
                     uri));
}

// The per-volume tree follows the verified filesystem UUID, even when the
// attachment ID and mount point change. A lookup never writes to the medium.
static void remount_metadata(void) {
    const char *first = "/tmp/gv-first", *second = "/tmp/gv-second";
    int admin = topology(TU_MOUNT_OPEN);
    CHECK(!mkdir(first, 0700) && !mkdir(second, 0700));
    g_autoptr(GFile) computer = g_file_new_for_uri("computer:///");
    g_autoptr(GFileMonitor) watch = g_file_monitor_directory(computer, 0, NULL, NULL);
    CHECK(watch);
    unsigned notifications = 0;
    g_signal_connect(watch, "changed", G_CALLBACK(computer_changed), &notifications);
    // Subscribe, then read the initial state on the same connection before
    // changing it externally. The monitor subscription itself is asynchronous.
    g_autoptr(GFile) entry = g_file_get_child(computer, "disk1p1.volume");
    check_destination(entry, NULL);
    attach(admin, first, TRUE);
    await(&notifications);
    check_destination(entry, "file:///tmp/gv-first");
    g_autoptr(GFile) file = g_file_new_for_path("/tmp/gv-first/HELLO.TXT");
    CHECK(g_file_set_attribute_string(file, "metadata::annotation", "portable", 0, NULL, NULL));
    attach(admin, first, FALSE);
    attach(admin, second, TRUE);
    g_autoptr(GFile) again = g_file_new_for_path("/tmp/gv-second/HELLO.TXT");
    g_autoptr(GFileInfo) info = g_file_query_info(again, "metadata::annotation", 0, NULL, NULL);
    CHECK(info &&
          !g_strcmp0(g_file_info_get_attribute_string(info, "metadata::annotation"), "portable"));
    notifications = 0;
    attach(admin, second, FALSE);
    await(&notifications);
    check_destination(entry, NULL);
    CHECK(g_file_monitor_cancel(watch));
    CHECK(!close(admin) && !rmdir(first) && !rmdir(second));
    puts("GVfs removable metadata followed the filesystem after remount");
}

static void loaded(GObject* source, GAsyncResult* result, gpointer data) {
    (void)source;
    *(GAsyncResult**)data = g_object_ref(result);
}

static void trash_event(GFileMonitor* monitor, GFile* child, GFile* other, GFileMonitorEvent event,
                        gpointer data) {
    (void)monitor;
    (void)other;
    g_autofree char* name = g_file_get_basename(child);
    if (name && g_str_has_prefix(name, "trash-test-") && event == G_FILE_MONITOR_EVENT_CREATED)
        ++*(unsigned*)data;
}

// Two subscribers watch the same directory while the client queries it.
// Force *identical* directory times around mutations, including on ext4.
// This must work before delivery to the watcher's own main context.
static void trash_checks(void) {
    g_autoptr(GFile) trash = g_file_new_for_uri("trash:///");
    g_autoptr(GFileMonitor) monitor = g_file_monitor_directory(trash, 0, NULL, NULL);
    g_autoptr(GFileMonitor) second = g_file_monitor_directory(trash, 0, NULL, NULL);
    CHECK(monitor && second);
    unsigned received = 0, duplicate = 0, at_cancel = 0;
    g_signal_connect(monitor, "changed", G_CALLBACK(trash_event), &received);
    g_signal_connect(second, "changed", G_CALLBACK(trash_event), &duplicate);
    g_autofree char* files = g_build_filename(g_get_user_data_dir(), "Trash", "files", NULL);
    CHECK(!g_mkdir_with_parents(files, 0700));
    const struct timespec fixed[2] = {{1700000000, 0}, {1700000000, 0}};
    for (int i = 0; i < 8; ++i) {
        g_autofree char* name = g_strdup_printf("trash-test-%d", i);
        g_autoptr(GFile) file = g_file_new_for_path(name);
        g_autoptr(GFile) entry = g_file_get_child(trash, name);
        CHECK(g_file_set_contents(name, name, -1, NULL));
        CHECK(!utimensat(AT_FDCWD, files, fixed, 0));
        CHECK(!g_file_query_exists(entry, NULL));
        CHECK(g_file_trash(file, NULL, NULL));
        CHECK(!utimensat(AT_FDCWD, files, fixed, 0));
        CHECK(g_file_query_exists(entry, NULL));
        if (!i) {
            await(&received);
            await(&duplicate);
            CHECK(g_file_monitor_cancel(second));
            at_cancel = duplicate;
            received = 0;
        }
        CHECK(g_file_move(entry, file, 0, NULL, NULL, NULL, NULL));
        CHECK(!utimensat(AT_FDCWD, files, fixed, 0));
        CHECK(!g_file_query_exists(entry, NULL));
        g_autofree char* bytes = NULL;
        CHECK(g_file_get_contents(name, &bytes, NULL, NULL) && !strcmp(bytes, name));
        CHECK(!unlink(name));
    }
    await(&received);
    CHECK(duplicate == at_cancel);
    CHECK(g_file_monitor_cancel(monitor));
    puts("GVfs watched trash and immediate restore with fixed timestamps passed");
}

static void async_read(GFile* file, gboolean cancelled) {
    g_autoptr(GCancellable) cancel = g_cancellable_new();
    g_autoptr(GAsyncResult) result = NULL;
    g_autoptr(GError) error = NULL;
    GPollFD p;
    CHECK(g_cancellable_make_pollfd(cancel, &p));
    if (cancelled) {
        g_cancellable_cancel(cancel);
        CHECK(g_poll(&p, 1, 0) == 1);
    }
    g_file_load_contents_async(file, cancel, loaded, &result);
    while (!result)
        g_main_context_iteration(NULL, TRUE);
    g_autofree char* contents = NULL;
    gboolean ok = g_file_load_contents_finish(file, result, &contents, NULL, NULL, &error);
    if (cancelled)
        CHECK(!ok && g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED));
    else
        CHECK(ok && !strcmp(contents, "Tunix text\n"));
    g_cancellable_release_fd(cancel);
}

static void desktop_tool(const char* tool, const char* path) {
    char* args[] = {(char*)tool, (char*)path, NULL};
    int status;
    CHECK(g_spawn_sync(NULL, args, NULL, G_SPAWN_SEARCH_PATH, NULL, NULL, NULL, NULL, &status,
                       NULL) &&
          !status);
}

// A missing home annotation tree can be sampled for one enumeration. The
// next one, in the very same process, must see the first committed note.
static void listing_metadata(void) {
    const char* key = "metadata::annotation";
    g_autoptr(GFile) directory = g_file_new_for_path("listing-metadata");
    CHECK(g_file_make_directory(directory, NULL, NULL));
    g_autoptr(GFile) target = g_file_get_child(directory, "target");
    g_autoptr(GFile) other = g_file_get_child(directory, "other");
    CHECK(g_file_replace_contents(target, "", 0, NULL, FALSE, 0, NULL, NULL, NULL));
    CHECK(g_file_replace_contents(other, "", 0, NULL, FALSE, 0, NULL, NULL, NULL));
    for (unsigned pass = 0; pass < 2; ++pass) {
        if (pass)
            CHECK(g_file_set_attribute_string(target, key, "visible", 0, NULL, NULL));
        g_autoptr(GFileEnumerator) entries =
            g_file_enumerate_children(directory, "standard::name,metadata::*",
                                      G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS, NULL, NULL);
        CHECK(entries);
        unsigned seen = 0;
        g_autoptr(GError) error = NULL;
        GFileInfo* info;
        while ((info = g_file_enumerator_next_file(entries, NULL, &error))) {
            const char* name = g_file_info_get_name(info);
            gboolean match = !strcmp(name, "target");
            CHECK(match || !strcmp(name, "other"));
            seen |= match ? 1 : 2;
            CHECK(!g_strcmp0(g_file_info_get_attribute_string(info, key),
                             pass && match ? "visible" : NULL));
            g_object_unref(info);
        }
        CHECK(!error && seen == 3 && g_file_enumerator_close(entries, NULL, NULL));
    }
    CHECK(g_file_delete(target, NULL, NULL));
    CHECK(g_file_delete(other, NULL, NULL));
    CHECK(g_file_delete(directory, NULL, NULL));
    puts("GVfs metadata visibility across fresh enumerations passed");
}

static void association(void) {
    const char* filename = "Tunix résumé 100%.txt";
    g_autoptr(GFile) file = g_file_new_for_path(filename);
    CHECK(g_file_set_contents(filename, "Tunix text\n", -1, NULL));
    CHECK(g_file_is_native(file));
    async_read(file, FALSE);
    async_read(file, TRUE);
    g_autoptr(GFileInfo) info =
        g_file_query_info(file, "standard::content-type,standard::icon", 0, NULL, NULL);
    CHECK(info && !g_strcmp0(g_file_info_get_content_type(info), "text/plain"));
    CHECK(G_IS_THEMED_ICON(g_file_info_get_icon(info)));
    CHECK(
        g_file_test("/usr/share/icons/Adwaita/scalable/places/folder.svg", G_FILE_TEST_IS_REGULAR));
    CHECK(g_file_set_attribute_string(file, "xattr::gv-test", "native", 0, NULL, NULL));
    char value[8];
    CHECK(getxattr(filename, "user.gv-test", value, sizeof value) == 6 &&
          !memcmp(value, "native", 6));

    // A desktop entry and an association belong to the login, never the
    // system image. %f must arrive as one argument, with no shell expansion.
    g_autofree char* dir = g_build_filename(g_get_user_data_dir(), "applications", NULL);
    CHECK(!g_mkdir_with_parents(dir, 0700));
    g_autofree char* path = g_build_filename(dir, "gv-test.desktop", NULL);
    CHECK(g_file_set_contents(
        path,
        "[Desktop Entry]\nType=Application\nName=Tunix test\n"
        "Exec=/usr/bin/gvfs-probe receive %f\nMimeType=text/plain;\nIcon=text-x-generic\n",
        -1, NULL));
    desktop_tool("desktop-file-validate", path);
    GList* handlers = g_app_info_get_all_for_type("text/plain");
    gboolean advertised = FALSE;
    for (GList* l = handlers; l; l = l->next)
        advertised |= !g_strcmp0(g_app_info_get_id(l->data), "gv-test.desktop");
    g_list_free_full(handlers, g_object_unref);
    CHECK(advertised);
    desktop_tool("update-desktop-database", dir);
    g_autoptr(GDesktopAppInfo) app = g_desktop_app_info_new("gv-test.desktop");
    CHECK(app && g_app_info_set_as_default_for_type(G_APP_INFO(app), "text/plain", NULL));
    g_autoptr(GAppInfo) chosen = g_app_info_get_default_for_type("text/plain", FALSE);
    CHECK(chosen && !g_strcmp0(g_app_info_get_id(chosen), "gv-test.desktop"));
    g_autofree char* uri = g_file_get_uri(file);
    CHECK(g_app_info_launch_default_for_uri(uri, NULL, NULL));
    g_autofree char* received = NULL;
    for (unsigned i = 0; !received && i < 500; ++i) {
        events();
        g_usleep(10000);
        g_file_get_contents("opened", &received, NULL, NULL);
    }
    g_autofree char* expected = g_file_get_path(file);
    CHECK(received && !strcmp(received, expected));
    puts("GVfs cancellable async IO, xattrs, MIME, icons and desktop dispatch passed");

    g_autoptr(GBookmarkFile) history = g_bookmark_file_new();
    g_bookmark_file_add_application(history, uri, "GVfs test", "gvfs-probe receive %f");
    g_bookmark_file_set_mime_type(history, uri, "text/plain");
    g_autofree char* recent = g_build_filename(g_get_user_data_dir(), "recently-used.xbel", NULL);
    CHECK(g_bookmark_file_to_file(history, recent, NULL));
}

static void setting_changed(GSettings* settings, const char* key, gpointer data) {
    g_autofree char* value = g_settings_get_string(settings, key);
    if (!strcmp(value, "prefer-dark"))
        ++*(unsigned*)data;
}

static void settings(void) {
    unsigned notified = 0;
    g_autoptr(GSettings) prefs = g_settings_new("org.gnome.desktop.interface");
    g_signal_connect(prefs, "changed::color-scheme", G_CALLBACK(setting_changed), &notified);
    g_autofree char* initial = g_settings_get_string(prefs, "color-scheme");
    CHECK(initial && !strcmp(initial, "default"));
    int status;
    CHECK(g_spawn_command_line_sync(
              "gsettings set org.gnome.desktop.interface color-scheme prefer-dark", NULL, NULL,
              &status, NULL) &&
          !status);
    await(&notified);
    puts("GVfs cross-process GSettings update passed");
}

int main(int argc, char** argv) {
    if (argc == 3 && !strcmp(argv[1], "receive"))
        return !g_file_set_contents("opened", argv[2], -1, NULL);
    if (argc == 3 && !strcmp(argv[1], "path")) {
        g_autoptr(GFile) file = g_file_new_for_uri(argv[2]);
        g_autofree char* path = g_file_get_path(file);
        g_autofree char* prefix = g_build_filename(g_get_user_runtime_dir(), "gvfs", NULL);
        CHECK(path && g_str_has_prefix(path, prefix) && path[strlen(prefix)] == '/');
        puts(path);
        return 0;
    }
    CHECK(argc == 2);
    if (!strcmp(argv[1], "topology"))
        topology_checks();
    else if (!strcmp(argv[1], "local"))
        CHECK(!strcmp(G_OBJECT_TYPE_NAME(g_vfs_get_default()), "GLocalVfs"));
    else if (!strcmp(argv[1], "trash"))
        trash_checks();
    else if (!strcmp(argv[1], "session")) {
        CHECK(!strcmp(G_OBJECT_TYPE_NAME(g_vfs_get_default()), "GDaemonVfs"));
        listing_metadata();
        remount_metadata();
        settings();
        association();
        prepare_archives();
    } else
        CHECK(0);
    return 0;
}
