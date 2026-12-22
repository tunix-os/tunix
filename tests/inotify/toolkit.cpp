// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

// Native integration check. File creation and removal both happen before
// dispatch, so a polling snapshot cannot reconstruct the sequence.
#include <gio/gio.h>
#include <tunix/sysctl.h>
#include <QCoreApplication>
#include <QElapsedTimer>
#include <QFile>
#include <QFileSystemWatcher>
#include <QSettings>
#include <QTemporaryDir>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <cstdio>
#include <cstring>

namespace {
void check(bool ok, const char* stage) {
    if (!ok) {
        dprintf(2, "inotify failure: toolkit %s (errno %d)\n", stage, errno);
        _exit(1);
    }
}

uint64_t setting(const char* name, uint64_t value = UINT64_MAX) {
    tunix_sysctl_request req{};
    req.version = TUNIX_SYSCTL_VERSION;
    req.bytes = sizeof(req);
    req.operation = value == UINT64_MAX ? TU_SYSCTL_READ : TU_SYSCTL_WRITE;
    req.value = value == UINT64_MAX ? 0 : value;
    snprintf(req.name, sizeof(req.name), "fs.inotify.%s", name);
    check(tunix_sysctl(&req) == 0, "watch census");
    return req.value;
}

uint64_t watches() {
    return setting("watches");
}

// Pump both dispatchers so a missing edge fails with a bounded diagnostic.
template <class Ready> void dispatch(Ready ready) {
    QElapsedTimer timer;
    timer.start();
    while (!ready() && timer.elapsed() < 5000) {
        QCoreApplication::processEvents();
        g_main_context_iteration(nullptr, FALSE);
        usleep(1000);
    }
}

struct Observed {
    bool created = false, renamed = false, deleted = false;
    bool qtDirectory = false, qtFile = false;

    bool complete() const {
        return created && renamed && deleted && qtDirectory && qtFile;
    }
};

void gioChange(GFileMonitor*, GFile* file, GFile* other, GFileMonitorEvent type, void* data) {
    auto& seen = *static_cast<Observed*>(data);
    char* name = g_file_get_basename(file);
    if (type == G_FILE_MONITOR_EVENT_CREATED && !strcmp(name, "first"))
        seen.created = true;
    if (type == G_FILE_MONITOR_EVENT_RENAMED && !strcmp(name, "first") && other) {
        char* target = g_file_get_basename(other);
        seen.renamed = !strcmp(target, "last");
        g_free(target);
    }
    if (type == G_FILE_MONITOR_EVENT_DELETED && !strcmp(name, "last"))
        seen.deleted = true;
    g_free(name);
}

// A file manager can monitor the same inode through several pathnames.
// Removing the first path must leave the other subscription usable.
void aliases() {
    QTemporaryDir directory("/tmp/watch-alias-XXXXXX");
    check(directory.isValid(), "alias directory");
    QFile first(directory.filePath("one"));
    const auto other = directory.filePath("two");
    check(first.open(QIODevice::WriteOnly), "create first link");
    first.close();
    const auto a = QFile::encodeName(first.fileName()), b = QFile::encodeName(other);
    check(!link(a.constData(), b.constData()), "create second link");
    QFileSystemWatcher qt;
    bool qtFirst = false, qtOther = false, gioOther = false;
    QObject::connect(&qt, &QFileSystemWatcher::fileChanged, [&](const QString& path) {
        qtFirst |= path == first.fileName();
        qtOther |= path == other;
    });
    check(qt.addPath(first.fileName()) && qt.addPath(other), "Qt aliases");
    auto watch = [](const QByteArray& path) {
        auto* file = g_file_new_for_path(path.constData());
        auto* monitor =
            g_file_monitor_file(file, G_FILE_MONITOR_WATCH_HARD_LINKS, nullptr, nullptr);
        g_object_unref(file);
        check(monitor, "GIO hard-link registration");
        return monitor;
    };
    auto* left = watch(a);
    auto* right = watch(b);
    check(g_file_monitor_cancel(left), "cancel first GIO alias");
    g_object_unref(left);
    g_signal_connect(
        right, "changed",
        G_CALLBACK(+[](GFileMonitor*, GFile*, GFile*, GFileMonitorEvent event, void* data) {
            if (event == G_FILE_MONITOR_EVENT_CHANGED)
                *static_cast<bool*>(data) = true;
        }),
        &gioOther);
    for (int round = 0; round < 2; ++round) {
        if (round)
            check(qt.removePath(first.fileName()), "cancel first Qt alias");
        qtFirst = qtOther = gioOther = false;
        check(first.open(QIODevice::Append) && first.write("x", 1) == 1, "append via first link");
        first.close();
        dispatch([&] { return qtOther && (round || qtFirst) && gioOther; });
        dprintf(1, "inotify aliases round=%d GIO=%d Qt=%d,%d\n", round, gioOther, qtFirst, qtOther);
        check(gioOther && qtOther && qtFirst == !round, "shared inode delivery");
    }
    // Losing a name is distinct from losing the shared inode.
    check(qt.addPath(first.fileName()) && first.remove(), "unlink first name");
    dispatch([&] { return qt.files().size() != 2; });
    check(qt.files() == QStringList{other}, "retire missing name only");
    g_file_monitor_cancel(right);
    g_object_unref(right);
}

// Notifications and content caching must agree about replacement. A theme
// change from Orbit to Bloom can keep both byte length and modification time.
void replacedSettings(const QTemporaryDir& dir) {
    const auto path = dir.filePath("settings.ini");
    const auto temp = dir.filePath("replacement");
    auto publish = [&](const char* layout) {
        QFile file(temp);
        const timespec times[2] = {{1700000000, 0}, {1700000000, 0}};
        const auto data = QByteArray("[General]\nlayout=") + layout + '\n';
        check(file.open(QIODevice::WriteOnly | QIODevice::NewOnly) &&
                  file.write(data) == data.size() && file.flush() &&
                  !futimens(file.handle(), times),
              "prepare settings");
        file.close();
        check(!::rename(QFile::encodeName(temp), QFile::encodeName(path)), "publish settings");
    };

    publish("orbit");
    QSettings settings(path, QSettings::IniFormat);
    check(settings.value("layout").toString() == "orbit", "initial settings");
    bool notified = false;
    QFileSystemWatcher watcher;
    check(watcher.addPath(path), "watch settings");
    QObject::connect(&watcher, &QFileSystemWatcher::fileChanged, [&] { notified = true; });
    publish("bloom");
    dispatch([&] { return notified; });
    check(notified, "replaced settings notification");
    settings.sync();
    check(settings.value("layout").toString() == "bloom", "refresh replaced settings");

    // A pending edit must also merge with the latest inode under the write lock.
    settings.setValue("pinned", true);
    publish("orbit");
    settings.sync();
    check(settings.status() == QSettings::NoError && settings.value("pinned").toBool() &&
              settings.value("layout").toString() == "orbit",
          "merge replaced settings");
    dprintf(1, "inotify Qt same-time settings refresh and merge passed\n");
}

// Editors commonly publish a temporary inode with rename(2). Exercise
// both a directory subscription and a direct hard-link subscription.
void replacement(const char* base) {
    auto* directory = g_file_new_for_path(base);
    auto* current = g_file_get_child(directory, "current");
    auto* saved = g_file_get_child(directory, "saved");
    auto* alternate = g_file_get_child(directory, "alternate");
    char* a = g_file_get_path(current);
    char* b = g_file_get_path(saved);
    char* c = g_file_get_path(alternate);
    auto append = [](const char* path) {
        int fd = open(path, O_WRONLY | O_APPEND | O_CREAT, 0600);
        check(fd >= 0 && write(fd, "x", 1) == 1 && !close(fd), "write settings");
    };
    append(a);
    append(b);
    check(!link(b, c), "link replacement");

    auto* parent =
        g_file_monitor_directory(directory, G_FILE_MONITOR_WATCH_MOVES, nullptr, nullptr);
    auto* file = g_file_monitor_file(current, G_FILE_MONITOR_WATCH_HARD_LINKS, nullptr, nullptr);
    check(parent && file, "watch settings");

    struct State {
        GFileMonitor* parent;
        GFile* current;
        bool directoryChanged = false, fileChanged = false, renamed = false;
    } seen{parent, current};

    auto changed =
        +[](GFileMonitor* source, GFile* name, GFile* other, GFileMonitorEvent event, void* data) {
            auto& state = *static_cast<State*>(data);
            if (source == state.parent && event == G_FILE_MONITOR_EVENT_RENAMED && other &&
                g_file_equal(other, state.current))
                state.renamed = true;
            if (event == G_FILE_MONITOR_EVENT_CHANGED && g_file_equal(name, state.current))
                (source == state.parent ? state.directoryChanged : state.fileChanged) = true;
        };
    for (auto* monitor : {parent, file}) {
        g_file_monitor_set_rate_limit(monitor, 0);
        g_signal_connect(monitor, "changed", G_CALLBACK(changed), &seen);
    }

    append(a);
    dispatch([&] { return seen.directoryChanged && seen.fileChanged; });
    dprintf(1, "inotify GIO simultaneous directory=%d file=%d\n", seen.directoryChanged,
            seen.fileChanged);
    check(!rename(b, a), "replace settings");
    dispatch([&] { return seen.renamed; });
    check(seen.renamed, "observe atomic save");
    seen.fileChanged = false;
    // Only the new direct inode watch can see this write via a different name.
    append(c);
    dispatch([&] { return seen.fileChanged; });
    dprintf(1, "inotify GIO follows replacement=%d\n", seen.fileChanged);
    check(seen.directoryChanged && seen.fileChanged, "GIO replacement delivery");
    for (auto* monitor : {file, parent}) {
        g_file_monitor_cancel(monitor);
        g_object_unref(monitor);
    }
    check(!unlink(a) && !unlink(c), "retire settings");
    for (auto* path : {a, b, c})
        g_free(path);
    for (auto* entry : {directory, current, saved, alternate})
        g_object_unref(entry);
}

void movedDirectory(const QTemporaryDir& base) {
    const auto initial = watches();
    const auto before = QFile::encodeName(base.filePath("before"));
    const auto after = QFile::encodeName(base.filePath("after"));
    check(!mkdir(before.constData(), 0700), "create monitored directory");
    auto* folder = g_file_new_for_path(before.constData());
    auto* monitor = g_file_monitor_directory(folder, G_FILE_MONITOR_NONE, nullptr, nullptr);
    check(monitor && watches() > initial, "directory subscription");
    check(!rename(before.constData(), after.constData()), "move monitored directory");
    // The directory still exists. GIO must retire its obsolete inode watch
    // when the original name is placed on the missing-path list.
    dispatch([&] { return watches() == initial; });
    check(watches() == initial, "GIO directory watch retained after move");
    g_file_monitor_cancel(monitor);
    g_object_unref(monitor);
    g_object_unref(folder);
    check(!rmdir(after.constData()), "remove moved directory");
}

void overflow() {
    QTemporaryDir first("/tmp/loss-a-XXXXXX");
    QTemporaryDir second("/tmp/loss-b-XXXXXX");
    check(first.isValid() && second.isValid(), "overflow fixture");
    QFile file(first.filePath("discarded"));
    check(file.open(QIODevice::WriteOnly), "create overflow target");
    file.close();

    const auto limit = setting("max_queued_events");
    const auto losses = setting("overflows");
    // Each new instance snapshots this setting. Both engines must receive
    // just the queue-wide marker, even if the GIO worker drains immediately.
    setting("max_queued_events", 0);
    QFileSystemWatcher qt;
    bool qtFirst = false, qtSecond = false, qtFile = false, gio = false;
    QObject::connect(&qt, &QFileSystemWatcher::directoryChanged, [&](const QString& path) {
        qtFirst |= path == first.path();
        qtSecond |= path == second.path();
    });
    QObject::connect(&qt, &QFileSystemWatcher::fileChanged,
                     [&](const QString& path) { qtFile |= path == file.fileName(); });
    check(qt.addPath(first.path()) && qt.addPath(second.path()) && qt.addPath(file.fileName()),
          "overflow registrations");
    auto* folder = g_file_new_for_path(first.path().toUtf8().constData());
    auto* monitor = g_file_monitor_directory(folder, G_FILE_MONITOR_NONE, nullptr, nullptr);
    setting("max_queued_events", limit);
    check(monitor, "GIO overflow registration");
    g_signal_connect(
        monitor, "changed",
        G_CALLBACK(+[](GFileMonitor*, GFile* path, GFile*, GFileMonitorEvent event, void* data) {
            if (event == G_FILE_MONITOR_EVENT_CHANGED &&
                g_file_query_file_type(path, G_FILE_QUERY_INFO_NONE, nullptr) ==
                    G_FILE_TYPE_DIRECTORY)
                *static_cast<bool*>(data) = true;
        }),
        &gio);
    check(file.remove(), "delete under overflow");
    dispatch([&] { return qtFirst && qtSecond && qtFile && gio; });
    dprintf(1, "inotify overflow callbacks GIO=%d Qt directories=%d,%d file=%d\n", gio, qtFirst,
            qtSecond, qtFile);
    check(setting("overflows") >= losses + 2 && qtFirst && qtSecond && qtFile && gio,
          "queue-wide invalidation");
    check(qt.files().isEmpty() && qt.directories().size() == 2, "lost file retirement");
    g_file_monitor_cancel(monitor);
    g_object_unref(monitor);
    g_object_unref(folder);
    dprintf(1, "GIO and Qt overflow recovery passed\n");
}
}

int main(int argc, char** argv) {
    QCoreApplication app(argc, argv);
    if (argc == 2 && !strcmp(argv[1], "overflow")) {
        overflow();
        return 0;
    }
    QTemporaryDir directory("/tmp/watch-tools-XXXXXX");
    check(directory.isValid(), "temp directory");
    Observed seen;
    const auto base = directory.path();
    const auto first = directory.filePath("first"), last = directory.filePath("last");
    auto* folder = g_file_new_for_path(base.toUtf8().constData());
    const auto initial = watches();
    GError* error = nullptr;
    auto* monitor = g_file_monitor_directory(folder, G_FILE_MONITOR_WATCH_MOVES, nullptr, &error);
    check(monitor && !error, "GFileMonitor");
    g_signal_connect(monitor, "changed", G_CALLBACK(gioChange), &seen);
    const auto gio = watches();
    dprintf(1, "inotify GIO backend=%s watches=%llu\n", G_OBJECT_TYPE_NAME(monitor),
            (unsigned long long)(gio - initial));
    check(gio > initial, "GIO did not create a native watch");
    QFileSystemWatcher qt;
    QObject::connect(&qt, &QFileSystemWatcher::directoryChanged,
                     [&](const QString& path) { seen.qtDirectory |= path == base; });
    QObject::connect(&qt, &QFileSystemWatcher::fileChanged,
                     [&](const QString& path) { seen.qtFile |= path == first; });
    check(qt.addPath(base) && watches() > gio, "QFileSystemWatcher directory registration");
    QFile file(first);
    check(file.open(QIODevice::WriteOnly), "create");
    check(qt.addPath(first) && watches() >= gio + 2, "QFileSystemWatcher file registration");
    check(file.write("ok", 2) == 2, "write");
    file.close();
    // A no-overwrite QFile rename can be implemented as link + unlink.
    check(!::rename(first.toUtf8().constData(), last.toUtf8().constData()) && QFile::remove(last),
          "rename, unlink");
    dispatch([&] { return seen.complete(); });
    dprintf(1, "inotify callbacks GIO create=%d rename=%d delete=%d Qt dir=%d file=%d\n",
            seen.created, seen.renamed, seen.deleted, seen.qtDirectory, seen.qtFile);
    check(seen.complete(), "missing change");
    check(qt.files().isEmpty() && qt.removePath(base), "Qt watch retirement");
    check(g_file_monitor_cancel(monitor), "GIO cancel");
    g_object_unref(monitor);
    g_object_unref(folder);
    aliases();
    replacedSettings(directory);
    replacement(base.toUtf8().constData());
    movedDirectory(directory);
    check(watches() == initial, "all toolkit watches retired");
    dprintf(1, "GIO and Qt native file monitors passed\n");
    return 0;
}
