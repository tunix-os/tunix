// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "layout_store.hpp"

#include <algorithm>
#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QSaveFile>
#include <QStandardPaths>
#include <QUuid>

namespace tunix::shell {
namespace {

QString read(const QString& path, QByteArray& bytes) {
    const QFileInfo info(path);
    if (!info.isFile() || info.isSymLink())
        return "Expected a regular file at " + path;
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        return file.errorString();
    bytes = file.readAll();
    return file.error() == QFile::NoError ? QString{} : file.errorString();
}

QString decode(const QByteArray& bytes, QJsonObject& result) {
    QJsonParseError code;
    const auto doc = QJsonDocument::fromJson(bytes, &code);
    if (code.error != QJsonParseError::NoError)
        return QString("Layout at byte %1: %2").arg(code.offset).arg(code.errorString());
    result = doc.object();
    return layoutError(result);
}

QString writeFile(const QString& path, const QByteArray& bytes) {
    QSaveFile file(path);
    if (!file.open(QIODevice::WriteOnly) || file.write(bytes) != bytes.size() || !file.commit())
        return file.errorString();
    return {};
}

QString userPath(const QString& path) {
    if (path.startsWith("~/"))
        return QDir::homePath() + path.sliced(1);
    return path.startsWith('/') ? path : QString{};
}

bool validName(const QString& name) {
    return !name.isEmpty() && name == name.trimmed() && name != "." && name != ".." &&
           std::all_of(name.begin(), name.end(), [](QChar c) {
               return c.isLetterOrNumber() || c == '-' || c == '_' || c == ' ' || c == '.';
           });
}
} // namespace

LayoutStore::LayoutStore(QObject* parent)
    : QObject(parent),
      directory_(QStandardPaths::writableLocation(QStandardPaths::GenericConfigLocation) +
                 "/tvvt-shell"),
      style_("vector") {
    // Editors often replace a file by rename. Watch both the inode for
    // writes and its directory for replacement, then re-arm on the new name.
    settle_.setSingleShot(true);
    settle_.setInterval(80);
    connect(&watcher_, &QFileSystemWatcher::directoryChanged, this, [this] { settle_.start(); });
    connect(&watcher_, &QFileSystemWatcher::fileChanged, this, [this] { settle_.start(); });
    connect(&settle_, &QTimer::timeout, this, &LayoutStore::refresh);
    committed_ = current_ = stock(style_);
    refresh();
    // Recovery belongs to startup only. Once a layout is visible, even a
    // theme layout with no override, a partial write must never replace it.
    if (present_ && !error_.isEmpty()) {
        QByteArray backup;
        QJsonObject candidate;
        if (read(directory_ + "/layout.previous.json", backup).isEmpty() &&
            decode(backup, candidate).isEmpty()) {
            following_ = false;
            committed_ = current_ = candidate;
        }
    }
}

QString LayoutStore::path() const {
    return directory_ + "/layout.json";
}

void LayoutStore::watch() {
    if (!watcher_.directories().contains(directory_) && QDir().mkpath(directory_))
        watcher_.addPath(directory_);
    if (!watcher_.files().contains(path()) && QFileInfo(path()).isFile())
        watcher_.addPath(path());
}

QJsonObject LayoutStore::stock(const QString& name) const {
    QJsonObject doc;
    QByteArray raw;
    if ((name == "vector" || name == "bloom" || name == "orbit") &&
        read(":/tvvt/layouts/" + name + ".json", raw).isEmpty() && decode(raw, doc).isEmpty())
        return doc;
    // A partial package upgrade must not strand the user without a menu.
    const QJsonObject menu{{"id", "session"}, {"type", "session"}};
    const QJsonObject panel{{"id", "main"}, {"zones", QJsonObject{{"end", QJsonArray{menu}}}}};
    return {{"version", 1}, {"panels", QJsonArray{panel}}};
}

bool LayoutStore::fail(const QString& reason) {
    error_ = reason;
    emit stateChanged();
    emit warning(reason);
    return false;
}

void LayoutStore::update(const QJsonObject& next) {
    if (current_ != next) {
        current_ = next;
        emit changed();
    }
    emit stateChanged();
}

void LayoutStore::followStyle(const QString& name) {
    if (name == style_)
        return;
    style_ = name;
    if (following_)
        committed_ = stock(name);
    if (editing()) {
        // The theme is a separate account preference. Undoing layout
        // changes should restore the current theme, never an old one.
        for (auto& revision : history_)
            if (revision.automatic)
                revision.layout = stock(name);
        if (followsTheme())
            update(history_[cursor_].layout);
    } else if (following_)
        update(committed_);
}

void LayoutStore::refresh() {
    watch();
    const bool present = QFileInfo::exists(path());
    QByteArray raw;
    if (present) {
        const auto reason = read(path(), raw);
        if (!reason.isEmpty()) {
            fail(reason);
            return;
        }
    }
    if (present == present_ && raw == disk_)
        return;
    present_ = present;
    disk_ = raw;
    if (editing()) {
        conflict_ = true;
        fail("Layout changed on disk. Save a copy or cancel to reload.");
        return;
    }
    QJsonObject candidate;
    if (present) {
        const auto reason = decode(raw, candidate);
        if (!reason.isEmpty()) {
            fail(reason);
            return;
        }
    }
    error_.clear();
    following_ = !present;
    committed_ = present ? candidate : stock(style_);
    update(committed_);
}

void LayoutStore::scan() {
    QDir folder(directory_ + "/layouts");
    saved_.clear();
    for (const auto& file :
         folder.entryList({"*.json"}, QDir::Files | QDir::NoSymLinks, QDir::Name))
        if (validName(file.chopped(5)))
            saved_.append(file.chopped(5));
}

void LayoutStore::begin() {
    if (editing())
        return;
    refresh();
    scan();
    history_ = {{current_, following_}};
    cursor_ = 0;
    emit stateChanged();
}

bool LayoutStore::preview(const QJsonObject& next, const QString& gesture) {
    return record(next, gesture, false);
}

bool LayoutStore::useTheme() {
    return record(stock(style_), {}, true);
}

bool LayoutStore::record(const QJsonObject& next, const QString& gesture, bool automatic) {
    if (!editing())
        return false;
    const auto reason = layoutError(next);
    if (!reason.isEmpty())
        return fail(reason);
    if (next == current_ && automatic == followsTheme())
        return true;
    history_.resize(cursor_ + 1);
    if (!gesture.isEmpty() && gesture == gesture_ && cursor_ > 0)
        history_[cursor_] = {next, automatic};
    else {
        history_.append(Revision{next, automatic});
        ++cursor_;
    }
    gesture_ = gesture;
    if (!conflict_)
        error_.clear();
    update(next);
    return true;
}

void LayoutStore::undo() {
    gesture_.clear();
    if (canUndo())
        update(history_[--cursor_].layout);
}

void LayoutStore::redo() {
    gesture_.clear();
    if (canRedo())
        update(history_[++cursor_].layout);
}

void LayoutStore::cancel() {
    if (!editing())
        return;
    cursor_ = -1;
    gesture_.clear();
    history_.clear();
    error_.clear();
    if (conflict_) {
        // Force a fresh read, including deletion, independent of the
        // watcher event that first noticed the competing edit.
        present_ = !QFileInfo::exists(path());
        conflict_ = false;
        refresh();
    }
    if (following_)
        committed_ = stock(style_);
    update(committed_);
}

bool LayoutStore::apply() {
    if (!editing() || conflict_)
        return false;
    QByteArray existing;
    if (present_ != QFileInfo::exists(path()) ||
        (present_ && (!read(path(), existing).isEmpty() || existing != disk_))) {
        conflict_ = true;
        return fail("Layout changed on disk. Save a copy or cancel to reload.");
    }
    if (dirty()) {
        if (!QDir().mkpath(directory_))
            return fail("Cannot create the layout directory");
        // Preserve a validated document, even after a broken external edit.
        const auto backup =
            writeFile(directory_ + "/layout.previous.json", QJsonDocument(committed_).toJson());
        if (!backup.isEmpty())
            return fail(backup);
        if (followsTheme()) {
            QFile file(path());
            if (present_ && !file.remove())
                return fail(file.errorString());
            disk_.clear();
        } else {
            const auto encoded = QJsonDocument(current_).toJson();
            const auto reason = writeFile(path(), encoded);
            if (!reason.isEmpty())
                return fail(reason);
            disk_ = encoded;
        }
        following_ = followsTheme();
        present_ = !following_;
        committed_ = current_;
        watch();
    }
    cancel();
    return true;
}

bool LayoutStore::preset(const QString& name) {
    return (name == "vector" || name == "bloom" || name == "orbit") && preview(stock(name));
}

bool LayoutStore::saveAs(const QString& name) {
    if (!editing())
        return false;
    if (!validName(name))
        return fail("Use letters, numbers, dots, spaces, - or _ for the name");
    const QString folder = directory_ + "/layouts";
    if (!QDir().mkpath(folder))
        return fail("Cannot create the layouts directory");
    const auto dest = folder + "/" + name + ".json";
    if (QFileInfo::exists(dest))
        return fail("A layout with that name already exists");
    const auto reason = writeFile(dest, QJsonDocument(current_).toJson());
    if (!reason.isEmpty())
        return fail(reason);
    scan();
    if (!conflict_)
        error_.clear();
    emit stateChanged();
    return true;
}

bool LayoutStore::importFile(const QString& filename) {
    if (!editing())
        return false;
    QJsonObject doc;
    QByteArray raw;
    const auto source = userPath(filename);
    if (source.isEmpty())
        return fail("Enter an absolute file path or ~/name.json");
    auto reason = read(source, raw);
    if (reason.isEmpty())
        reason = decode(raw, doc);
    return reason.isEmpty() ? preview(doc) : fail(reason);
}

bool LayoutStore::exportFile(const QString& filename) {
    if (!editing())
        return false;
    const auto path = userPath(filename);
    if (!path.endsWith(".json"))
        return fail("Choose a new .json file with an absolute path or ~/name.json");
    const QFileInfo dest(path);
    if ((dest.fileName() == "layout.json" || dest.fileName() == "layout.previous.json") &&
        dest.dir().canonicalPath() == QDir(directory_).canonicalPath())
        return fail("Use Done to publish a layout. Export to another file.");
    // An export must never clobber a file, even if another program creates
    // the selected name while the editor is open.
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly | QIODevice::NewOnly))
        return fail(file.errorString());
    const auto data = QJsonDocument(current_).toJson();
    if (file.write(data) != data.size() || !file.flush()) {
        const auto reason = file.errorString();
        file.remove();
        return fail(reason);
    }
    if (!conflict_)
        error_.clear();
    emit stateChanged();
    return true;
}

bool LayoutStore::load(const QString& name) {
    return validName(name) && importFile(directory_ + "/layouts/" + name + ".json");
}

bool LayoutStore::restore() {
    return importFile(directory_ + "/layout.previous.json");
}

QUrl LayoutStore::localImage(const QString& path) const {
    if (!path.startsWith('/') || path.startsWith("//") || !QFileInfo(path).isFile())
        return {};
    return QUrl::fromLocalFile(path);
}

QString LayoutStore::newId() const {
    return QUuid::createUuid().toString(QUuid::WithoutBraces);
}
} // namespace tunix::shell
