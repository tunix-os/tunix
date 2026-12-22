// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "catalog.hpp"
#include "process.hpp"
#include <QDir>
#include <QFile>
#include <QSet>
#include <QStandardPaths>
#include <algorithm>
#include <dirent.h>
#include <sys/inotify.h>
#include <sys/stat.h>
#include <unistd.h>

namespace tunix::search {

Entry::Entry(Kind kind, QString title, QString subtitle, QString icon, QString target,
             QString keywords)
    : kind(kind), title(std::move(title)), subtitle(std::move(subtitle)), icon(std::move(icon)),
      target(std::move(target)), folded(this->title.toCaseFolded()),
      aliases(keywords.toCaseFolded()) {}

Catalog::Catalog() : descriptor(inotify_init1(IN_CLOEXEC | IN_NONBLOCK)) {}

Catalog::~Catalog() {
    if (descriptor >= 0)
        close(descriptor);
}

void Catalog::order() {
    std::sort(entries.begin(), entries.end(), [](const Entry& a, const Entry& b) {
        if (a.folded != b.folded)
            return a.folded < b.folded;
        if (a.kind != b.kind)
            return a.kind < b.kind;
        return a.target < b.target;
    });
}

bool Catalog::changed() const {
    // The size of a read is just an event-loop quantum. The notifier remains
    // readable while more whole records are pending.
    alignas(inotify_event) char buffer[16384];
    ssize_t count = read(descriptor, buffer, sizeof(buffer));
    if (count < 0)
        return errno != EINTR && errno != EAGAIN;
    for (ssize_t i = 0; i < count;) {
        const auto& event = *reinterpret_cast<const inotify_event*>(buffer + i);
        // Watch the nearest existing ancestor of missing XDG directories.
        // Unrelated activity (e.g. editor saves in HOME) is not a catalog edit.
        if (!location.isEmpty() || !event.len || (event.mask & IN_ISDIR) ||
            QByteArrayView(event.name).endsWith(".desktop"))
            return true;
        i += sizeof(event) + event.len;
    }
    return false;
}

namespace {
void watch(Catalog& catalog, QString path) {
    const bool app = catalog.location.isEmpty();
    const uint32_t changes = IN_CREATE | IN_DELETE | IN_MOVE | IN_DELETE_SELF | IN_MOVE_SELF |
                             IN_ONLYDIR | (app ? IN_CLOSE_WRITE | IN_ATTRIB : 0);
    while (catalog.descriptor >= 0) {
        if (inotify_add_watch(catalog.descriptor, QFile::encodeName(path), changes) >= 0)
            return;
        if (errno != ENOENT || path == "/")
            break;
        path = QFileInfo(path).absolutePath();
    }
    // Display the snapshot even if the watch budget is exhausted. Reopen
    // triggers revalidation in this case and Ctrl+R always forces a rescan.
    catalog.watched = false;
}

bool readCatalog(Catalog& catalog, const QByteArray& paths, const QStringList& ids,
                 const Stop& cancelled) {
    if (ids.isEmpty())
        return true;
    QProcess process;
    shell::prepareChild(process);
    process.setProcessChannelMode(QProcess::ForwardedErrorChannel);
    process.start("/usr/libexec/tvvt-launch", {"--catalog"});
    if (process.write(paths) != paths.size())
        return false;
    process.closeWriteChannel();
    while (!process.waitForFinished(250)) {
        if (process.state() == QProcess::NotRunning || cancelled->load(std::memory_order_relaxed))
            return false;
    }
    if (process.exitStatus() != QProcess::NormalExit || process.exitCode())
        return false;

    const auto bytes = process.readAllStandardOutput();
    QByteArrayView data(bytes);
    auto field = [&]() -> QString {
        const auto end = data.indexOf('\0');
        if (end < 0)
            return {};
        QString value = QString::fromUtf8(data.first(end));
        data.slice(end + 1);
        return value;
    };
    for (const auto& id : ids) {
        auto name = field();
        if (name.isNull())
            return false;
        if (name.isEmpty())
            continue;
        auto description = field();
        auto icon = field();
        auto keywords = field();
        if (keywords.isNull())
            return false;
        catalog.entries.emplaceBack(Kind::App, name, description, icon, id,
                                    keywords + id.chopped(8));
    }
    return data.isEmpty();
}

using Dir = std::unique_ptr<DIR, decltype(&closedir)>;

bool isDirectory(const dirent& entry, const QByteArray& path, bool follow) {
    if (entry.d_type == DT_DIR)
        return true;
    if (entry.d_type != DT_UNKNOWN && !(follow && entry.d_type == DT_LNK))
        return false;
    struct stat st;
    return !(follow ? stat(path, &st) : lstat(path, &st)) && S_ISDIR(st.st_mode);
}
}

Snapshot applications(const Stop& cancelled) {
    QByteArray paths;
    QStringList ids;
    auto result = std::make_shared<Catalog>();
    QSet<QString> seen;
    for (const QString& root :
         QStandardPaths::standardLocations(QStandardPaths::ApplicationsLocation)) {
        // First file wins even when Hidden=true masks a system application.
        // Do not follow directory symlinks recursively.
        QStringList pending{root};
        while (!pending.empty()) {
            const QString path = pending.takeLast();
            watch(*result, path);
            const auto prefix = QFile::encodeName(path + '/');
            Dir dir(opendir(prefix), closedir);
            if (!dir)
                continue;
            while (auto* item = readdir(dir.get())) {
                if (cancelled->load(std::memory_order_relaxed))
                    return {};
                QByteArrayView name(item->d_name);
                if (name == "." || name == "..")
                    continue;
                // The ID will make a round trip through QString and GIO.
                // Reject lossy names instead of launching a different file
                // with the Unicode replacement character in its name.
                if (!name.isValidUtf8())
                    continue;
                const auto file = prefix + item->d_name;
                if (isDirectory(*item, file, false)) {
                    pending.append(QFile::decodeName(file));
                    continue;
                }
                if (!name.endsWith(".desktop"))
                    continue;
                // A FIFO in an applications directory must never block a scan.
                struct stat st;
                if (item->d_type != DT_REG && (stat(file, &st) || !S_ISREG(st.st_mode)))
                    continue;
                auto id = QFile::decodeName(file).mid(root.size() + 1).replace('/', '-');
                if (seen.contains(id))
                    continue;
                seen.insert(id);
                paths.append(file).append('\0');
                ids.append(id);
            }
        }
    }
    if (!readCatalog(*result, paths, ids, cancelled)) {
        if (cancelled->load(std::memory_order_relaxed))
            return {};
        result->entries.clear();
        result->error = "Application index unavailable · Ctrl+R to retry";
        result->watched = false;
    }
    result->order();
    return result;
}

Snapshot directory(const QString& location, const Stop& cancelled) {
    auto result = std::make_shared<Catalog>();
    result->location = location;
    watch(*result, location);
    const auto prefix = QFile::encodeName(location);
    Dir dir(opendir(prefix), closedir);
    if (!dir) {
        result->error = QString::fromLocal8Bit(strerror(errno));
        return result;
    }
    for (;;) {
        if (cancelled->load(std::memory_order_relaxed))
            return {};
        errno = 0;
        auto* item = readdir(dir.get());
        if (!item) {
            if (errno)
                result->error = QString::fromLocal8Bit(strerror(errno));
            break;
        }
        QByteArrayView bytes(item->d_name);
        if (bytes == "." || bytes == "..")
            continue;
        QString name = QFile::decodeName(item->d_name);
        if (QFile::encodeName(name) != bytes)
            continue; // A lossy conversion could retarget a different file.
        const bool folder = isDirectory(*item, prefix + item->d_name, true);
        result->entries.emplaceBack(folder ? Kind::Folder : Kind::File, name, location,
                                    folder ? QStringLiteral("folder") : QString(), name);
    }
    result->order();
    return result;
}

} // namespace tunix::search
