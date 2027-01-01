// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "widget_catalog.hpp"

#include <algorithm>
#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QStandardPaths>

namespace tunix::shell {
namespace {

bool named(const QString& id) {
    return !id.isEmpty() && std::all_of(id.cbegin(), id.cend(), [](QChar c) {
        return c.isLetterOrNumber() || c == '-' || c == '_' || c == '.';
    });
}

bool integer(const QJsonValue& v) {
    return v.isDouble() && double(v.toInt()) == v.toDouble();
}

// A package may change its options independently of an imported layout.
// Resolve each value against the *current* schema, retaining old settings
// on disk so changing back to an older widget remains lossless.
bool accepts(const QJsonObject& field, const QJsonValue& value) {
    const auto type = field["type"].toString();
    if (type == "toggle")
        return value.isBool();
    if (type == "text")
        return value.isString();
    if (type == "choice")
        return value.isString() && field["choices"].toArray().contains(value);
    return type == "integer" && integer(value) && integer(field["min"]) && integer(field["max"]) &&
           value.toInt() >= field["min"].toInt() && value.toInt() <= field["max"].toInt();
}

bool validOptions(const QJsonValue& options) {
    if (options.isUndefined())
        return true;
    if (!options.isArray())
        return false;
    QSet<QString> keys;
    for (const auto& entry : options.toArray()) {
        const auto field = entry.toObject();
        const auto key = field["key"].toString();
        if (!named(key) || !key.front().isLetter() || keys.contains(key) ||
            field["label"].toString().trimmed().isEmpty() || !accepts(field, field["default"]))
            return false;
        if (field["type"] == "choice")
            for (const auto& choice : field["choices"].toArray())
                if (choice.toString().trimmed().isEmpty())
                    return false;
        keys.insert(key);
    }
    return true;
}

// A value package may select only a public, read-only stock reading.
// No QML, model expressions, commands or file names are evaluated here.
QVariantMap manifest(const QString& folder, const QString& id) {
    QFile info(folder + "/widget.json");
    if (QFileInfo(info).isSymLink() || !QFileInfo(info).isFile() || !info.open(QFile::ReadOnly))
        return {};
    const auto doc = QJsonDocument::fromJson(info.readAll()).object();
    const auto title = doc["name"].toString().trimmed();
    const auto kind = doc["kind"].toString();
    if (doc["api"].toInt() != 1 || title.isEmpty() || doc["id"] != id ||
        (kind != "value" && kind != "qml"))
        return {};
    const QStringList metrics{"clock", "cpu", "memory", "disk", "network", "note"};
    const auto metric = doc["metric"].toString();
    if (kind == "value" && !metrics.contains(metric))
        return {};
    const auto icon = doc["icon"].toString();
    QVariantMap data{{"type", "ext." + id},
                     {"title", title},
                     {"kind", kind},
                     {"icon", metrics.contains(icon) ? (icon == "clock" ? "time" : icon) : "grid"},
                     {"desktop", true},
                     {"folder", folder},
                     {"metric", metric},
                     {"prefix", doc["prefix"].toString()},
                     {"suffix", doc["suffix"].toString()}};
    if (kind == "qml") {
        if (!validOptions(doc["options"]))
            return {};
        data["options"] = doc["options"].toArray().toVariantList();
    }
    if (doc["width"].toInt() > 0)
        data["width"] = doc["width"].toInt();
    return data;
}

} // namespace

WidgetCatalog::WidgetCatalog(QObject* parent) : QObject(parent) {
    debounce_.setSingleShot(true);
    debounce_.setInterval(100);
    auto changedPath = [this](const QString& path) {
        modified_.insert(path);
        debounce_.start();
    };
    connect(&watch_, &QFileSystemWatcher::directoryChanged, this, changedPath);
    connect(&watch_, &QFileSystemWatcher::fileChanged, this, changedPath);
    connect(&debounce_, &QTimer::timeout, this, &WidgetCatalog::scan);
    scan();
}

void WidgetCatalog::scan() {
    const auto local = QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation) +
                       "/tvvt-shell/widgets";
    QDir().mkpath(local);
    const auto system = QStringLiteral("/usr/share/tvvt-shell/widgets");
    QHash<QString, QVariantMap> previous;
    for (const auto& item : std::as_const(entries_)) {
        const auto map = item.toMap();
        previous.insert(map["folder"].toString(), map);
    }

    QSet<QString> seen, wanted;
    QVariantList next;
    for (const QString& base : {local, system}) {
        QDir dir(base);
        if (!dir.exists()) {
            // An optional package may install the first widget while
            // the shell is running. Watch the already installed parent.
            const auto parent = QFileInfo(base).absolutePath();
            if (QDir(parent).exists())
                wanted.insert(parent);
            continue;
        }
        wanted.insert(base);
        const auto folders =
            dir.entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot | QDir::NoSymLinks, QDir::Name);
        for (const auto& entry : folders) {
            const auto id = entry.fileName();
            if (!named(id) || seen.contains(id))
                continue;
            const auto path = entry.canonicalFilePath();
            if (path.isEmpty())
                continue;
            wanted.insert(path);
            const auto meta = path + "/widget.json";
            if (QFileInfo(meta).isFile() && !QFileInfo(meta).isSymLink())
                wanted.insert(meta);
            auto item = manifest(path, id);
            if (item.isEmpty())
                continue;
            if (item["kind"] == "qml") {
                const auto main = path + "/main.qml";
                if (!QFileInfo(main).isFile() || QFileInfo(main).isSymLink())
                    continue;
                // The editor's atomic replace may invalidate a file watch.
                // Observe both files and their containing directory.
                bool reload = modified_.contains(path);
                for (const auto& f : QDir(path).entryList({"*.qml", "*.js", "*.mjs"},
                                                          QDir::Files | QDir::NoSymLinks)) {
                    const auto script = path + "/" + f;
                    wanted.insert(script);
                    reload |= modified_.contains(script);
                }
                const auto old = previous.value(path);
                item["source"] = main;
                item["revision"] = reload || !old.contains("revision")
                                       ? QVariant::fromValue(++serial_)
                                       : old["revision"];
            }
            seen.insert(id);
            next.append(item);
        }
    }
    const auto watched = watch_.directories() + watch_.files();
    for (const auto& path : watched)
        if (!wanted.remove(path))
            watch_.removePath(path);
    if (!wanted.isEmpty())
        watch_.addPaths(wanted.values());
    modified_.clear();
    if (next != entries_) {
        entries_ = next;
        emit changed();
    }
}

QVariantMap WidgetCatalog::resolve(const QVariantList& options, const QVariantMap& saved) const {
    QVariantMap values;
    for (const auto& option : options) {
        const auto field = QJsonObject::fromVariantMap(option.toMap());
        const auto key = field["key"].toString();
        const auto value = saved.value(key);
        values.insert(key, accepts(field, QJsonValue::fromVariant(value))
                               ? value
                               : field["default"].toVariant());
    }
    return values;
}

QString WidgetCatalog::sourceText(const QString& type, bool desktop) const {
    for (const auto& value : entries_) {
        const auto item = value.toMap();
        if (item["type"] != type || item["kind"] != "qml")
            continue;
        QFile f(item["source"].toString());
        if (QFileInfo(f).isSymLink() || !f.open(QIODevice::ReadOnly))
            return {};
        return QString::fromUtf8(f.readAll());
    }
    // These are also the sources compiled by qmlcachegen for unedited
    // widgets. Outside the module its implicit self-import must be explicit.
    const auto name = desktop                ? "CardReading"
                      : type == "tasks"      ? "Tasks"
                      : type == "tray"       ? "Tray"
                      : type == "workspaces" ? "Workspaces"
                      : type == "separator"  ? "Divider"
                      : type == "spacer"     ? "Spacer"
                                             : "ActionWidget";
    QFile f(QStringLiteral(":/tvvt/%1.qml").arg(name));
    if (!f.open(QIODevice::ReadOnly))
        return {};
    auto text = QString::fromUtf8(f.readAll());
    text.insert(text.indexOf("import QtQuick"), "import Tunix.Shell\n");
    return text;
}

} // namespace tunix::shell
