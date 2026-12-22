// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

// Sample the same client paths as a file manager. Time only the named work,
// with the caller and the session bus already running in a private login.
#include <archive.h>
#include <archive_entry.h>
#include <gio/gio.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define CHECK(expr)                                                                                \
    do {                                                                                           \
        if (!(expr)) {                                                                             \
            fprintf(stderr, "GVfs failure benchmark line %d: %s\n", __LINE__, #expr);              \
            exit(1);                                                                               \
        }                                                                                          \
    } while (0)

static guint64 now(void) {
    struct timespec t;
    CHECK(!clock_gettime(CLOCK_MONOTONIC, &t));
    return (guint64)t.tv_sec * 1000000000 + t.tv_nsec;
}

enum { samples = 1000 };

struct dispatch {
    GMainContext* consumer;
    GAsyncQueue* ready;
    guint64 start;
    guint64 latency[samples];
    unsigned count;
};

static gboolean delivered(gpointer data) {
    struct dispatch* d = data;
    d->latency[d->count++] = now() - d->start;
    return G_SOURCE_REMOVE;
}

static gpointer producer(gpointer data) {
    struct dispatch* d = data;
    for (unsigned i = 0; i < samples; ++i) {
        g_async_queue_pop(d->ready);
        d->start = now();
        g_main_context_invoke(d->consumer, delivered, d);
    }
    return NULL;
}

static int compare(const void* left, const void* right) {
    guint64 a = *(const guint64*)left, b = *(const guint64*)right;
    return (a > b) - (a < b);
}

static void wakeups(void) {
    struct dispatch d = {.consumer = g_main_context_new(), .ready = g_async_queue_new()};
    // Keep ownership on this thread so invoke() must marshal the callback.
    CHECK(g_main_context_acquire(d.consumer));
    GThread* worker = g_thread_new("gv-producer", producer, &d);
    for (unsigned i = 0; i < samples; ++i) {
        g_async_queue_push(d.ready, &d);
        while (d.count <= i)
            g_main_context_iteration(d.consumer, TRUE);
    }
    g_thread_join(worker);
    g_main_context_release(d.consumer);
    g_main_context_unref(d.consumer);
    g_async_queue_unref(d.ready);
    qsort(d.latency, samples, sizeof *d.latency, compare);
    printf("GVfs timing invoke samples=%u p50_ns=%lu p95_ns=%lu p99_ns=%lu\n", samples,
           d.latency[samples / 2], d.latency[95 * samples / 100], d.latency[99 * samples / 100]);
}

static const char* basic = "standard::name,standard::type,standard::size";

static guint64 enumerate(GFile* dir, unsigned expected, const char* attributes) {
    guint64 start = now();
    g_autoptr(GError) error = NULL;
    g_autoptr(GFileEnumerator) e = g_file_enumerate_children(
        dir, attributes, G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS, NULL, &error);
    CHECK(e);
    unsigned count = 0;
    GFileInfo* info;
    while ((info = g_file_enumerator_next_file(e, NULL, &error))) {
        CHECK(g_file_info_get_name(info));
        ++count;
        g_object_unref(info);
    }
    CHECK(!error && g_file_enumerator_close(e, NULL, NULL) && count == expected);
    return now() - start;
}

enum { directory_files = 1024, passes = 9 };

static void scan_child(const char* mode) {
    gboolean local = !strcmp(mode, "local");
    CHECK(local || !strcmp(mode, "session"));
    if (local)
        CHECK(g_setenv("GIO_USE_VFS", "local", TRUE));
    CHECK(!strcmp(G_OBJECT_TYPE_NAME(g_vfs_get_default()), local ? "GLocalVfs" : "GDaemonVfs"));
    g_autoptr(GFile) dir = g_file_new_for_path("records");
    CHECK(g_file_is_native(dir));
    // Include the extra attributes a graphical file list commonly requests.
    const char* detail = "standard::name,standard::type,standard::size,"
                         "standard::icon,standard::content-type,metadata::*";
    enumerate(dir, directory_files, basic);
    enumerate(dir, directory_files, detail);
    guint64 scan = enumerate(dir, directory_files, basic);
    guint64 listing = enumerate(dir, directory_files, detail);
    printf("%lu %lu\n", scan, listing);
}

static void directories(void) {
    CHECK(!mkdir("records", 0700));
    for (unsigned i = 0; i < directory_files; ++i) {
        g_autofree char* path = g_strdup_printf("records/%08u.txt", i);
        CHECK(g_file_set_contents_full(path, "test", 4, G_FILE_SET_CONTENTS_NONE, 0600, NULL));
    }
    // The local file implementation consults the process default VFS during
    // attribute lookup. Merely constructing a second GFile in this process
    // would time the same provider twice. Alternate fresh processes and
    // exclude startup, activation and warm-up from the measurements.
    guint64 basic_times[2][passes], detail_times[2][passes];
    for (unsigned i = 0; i < passes; ++i) {
        for (unsigned j = 0; j < 2; ++j) {
            unsigned index = (i + j) % 2;
            char* args[] = {"gvfs-bench", index ? "session" : "local", NULL};
            g_autofree char* result = NULL;
            int status;
            CHECK(g_spawn_sync(NULL, args, NULL, G_SPAWN_SEARCH_PATH, NULL, NULL, &result, NULL,
                               &status, NULL) &&
                  !status);
            CHECK(sscanf(result, "%lu %lu", &basic_times[index][i], &detail_times[index][i]) == 2);
        }
    }
    for (unsigned i = 0; i < 2; ++i) {
        qsort(basic_times[i], passes, sizeof(guint64), compare);
        qsort(detail_times[i], passes, sizeof(guint64), compare);
    }
    printf("GVfs timing directory files=%u passes=%u local_p50_ns=%lu session_p50_ns=%lu\n",
           directory_files, passes, basic_times[0][passes / 2], basic_times[1][passes / 2]);
    printf("GVfs timing detailed files=%u passes=%u local_p50_ns=%lu session_p50_ns=%lu\n",
           directory_files, passes, detail_times[0][passes / 2], detail_times[1][passes / 2]);
}

static void cached_reads(void) {
    guint64 start = now();
    g_autoptr(GVolumeMonitor) m = g_volume_monitor_get();
    GList* volumes = g_volume_monitor_get_volumes(m);
    unsigned count = g_list_length(volumes);
    CHECK(count);
    g_list_free_full(volumes, g_object_unref);
    guint64 cold = now() - start;
    const unsigned calls = 10000;
    start = now();
    for (unsigned i = 0; i < calls; ++i) {
        volumes = g_volume_monitor_get_volumes(m);
        CHECK(g_list_length(volumes) == count);
        g_list_free_full(volumes, g_object_unref);
    }
    printf("GVfs timing volumes count=%u cold_ns=%lu calls=%u mean_ns=%lu\n", count, cold, calls,
           (now() - start) / calls);
    g_autoptr(GSettings) s = g_settings_new("org.gnome.desktop.interface");
    CHECK(g_settings_get_enum(s, "color-scheme") == 0);
    start = now();
    for (unsigned i = 0; i < calls; ++i)
        CHECK(g_settings_get_enum(s, "color-scheme") == 0);
    printf("GVfs timing settings calls=%u mean_ns=%lu\n", calls, (now() - start) / calls);
}

static void archives(unsigned files) {
    g_autofree char* path = g_strdup_printf("flat%u.tar", files);
    struct archive* a = archive_write_new();
    CHECK(a && archive_write_set_format_ustar(a) == ARCHIVE_OK);
    CHECK(archive_write_open_filename(a, path) == ARCHIVE_OK);
    struct archive_entry* entry = archive_entry_new();
    CHECK(entry);
    for (unsigned i = 0; i < files; ++i) {
        g_autofree char* name = g_strdup_printf("%08u.txt", i);
        archive_entry_set_pathname(entry, name);
        archive_entry_set_filetype(entry, AE_IFREG);
        archive_entry_set_perm(entry, 0644);
        archive_entry_set_size(entry, 4);
        CHECK(archive_write_header(a, entry) == ARCHIVE_OK);
        CHECK(archive_write_data(a, "test", 4) == 4);
        archive_entry_clear(entry);
    }
    archive_entry_free(entry);
    CHECK(archive_write_free(a) == ARCHIVE_OK);
    g_autoptr(GFile) source = g_file_new_for_path(path);
    g_autofree char* uri = g_file_get_uri(source);
    g_autofree char* escaped = g_uri_escape_string(uri, NULL, FALSE);
    g_autofree char* host = g_uri_escape_string(escaped, NULL, FALSE);
    g_autofree char* mount = g_strdup_printf("archive://%s/", host);
    g_autoptr(GFile) dir = g_file_new_for_uri(mount);
    // Include the CLI startup and backend activation in the cold mount.
    gchar* argv[] = {"gio", "mount", mount, NULL, NULL};
    int status;
    guint64 start = now();
    CHECK(g_spawn_sync(NULL, argv, NULL, G_SPAWN_SEARCH_PATH, NULL, NULL, NULL, NULL, &status,
                       NULL) &&
          !status);
    guint64 ready = now() - start;
    guint64 scan = enumerate(dir, files, basic);
    printf("GVfs timing archive files=%u mount_ns=%lu enumerate_ns=%lu\n", files, ready, scan);
    argv[2] = "-u";
    argv[3] = mount;
    CHECK(g_spawn_sync(NULL, argv, NULL, G_SPAWN_SEARCH_PATH, NULL, NULL, NULL, NULL, &status,
                       NULL) &&
          !status);
    CHECK(!unlink(path));
}

int main(int argc, char** argv) {
    if (argc == 2) {
        scan_child(argv[1]);
        return 0;
    }
    CHECK(argc == 1);
    CHECK(!g_strcmp0(G_OBJECT_TYPE_NAME(g_vfs_get_default()), "GDaemonVfs"));
    wakeups();
    cached_reads();
    directories();
    archives(512);
    archives(2048);
    archives(8192);
    return 0;
}
