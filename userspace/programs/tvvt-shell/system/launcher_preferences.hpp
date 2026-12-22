// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once

#include <QDir>
#include <QHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTemporaryFile>
#include <cstdio>
#include <QSettings>
#include <QStandardPaths>

namespace tunix::search {
/// User configuration and history are separate so replacing a configuration
/// never resets pins. Appearance and the panel use the same key names.
inline QString configPath() {
    return QStandardPaths::writableLocation(QStandardPaths::GenericConfigLocation) +
           "/tvvt-shell/launcher.ini";
}

inline QString statePath() {
    return QStandardPaths::writableLocation(QStandardPaths::GenericStateLocation) +
           "/tvvt-shell/launcher.json";
}

struct Usage {
    qint64 last = 0; ///< Last accepted app launch in milliseconds since the Unix epoch.
    int count = 0;
};

/// Paths and shell commands are never added to the usage file.
struct Preferences {
    QStringList disabled;
    QStringList pins;
    QHash<QString, Usage> recent;
    bool remember = true;

    bool enabled(const QString& provider) const {
        return !disabled.contains(provider);
    }

    void load();
    bool save() const;
};

inline void Preferences::load() {
    QSettings ini(configPath(), QSettings::IniFormat);
    disabled.clear();
    ini.beginGroup("Providers");
    for (const auto& provider : ini.childKeys())
        if (!ini.value(provider).toBool())
            disabled.append(provider.toLower());
    ini.endGroup();
    remember = ini.value("History/Remember", true).toBool();
    pins = {"tvvtt.desktop", "pcmanfm-qt.desktop", "tunix-appearance.desktop", "geany.desktop"};
    recent.clear();
    QFile file(statePath());
    if (!file.open(QIODevice::ReadOnly))
        return;
    const auto root = QJsonDocument::fromJson(file.readAll()).object();
    if (const auto stored = root["pins"]; stored.isArray()) {
        pins.clear();
        for (const auto& item : stored.toArray())
            if (item.isString())
                pins.append(item.toString());
        pins.removeDuplicates();
    }
    if (remember) {
        const auto usage = root["recent"].toObject();
        for (auto it = usage.begin(); it != usage.end(); ++it) {
            const auto row = it.value().toObject();
            recent.insert(it.key(), {row["last"].toInteger(), qMax(0, row["count"].toInt())});
        }
    }
}

inline bool Preferences::save() const {
    const auto path = statePath();
    if (!QDir().mkpath(QFileInfo(path).absolutePath()))
        return false;
    // This is replaceable history. Publish a private sibling atomically,
    // leaving persistence to normal writeback. QSaveFile::commit would
    // synchronously drain the journal on every successful application launch.
    QTemporaryFile file(path + ".XXXXXX");
    if (!file.open() || !file.setPermissions(QFile::ReadOwner | QFile::WriteOwner))
        return false;
    QJsonObject usage;
    if (remember)
        for (auto it = recent.cbegin(); it != recent.cend(); ++it)
            usage.insert(it.key(), QJsonObject{{"last", it->last}, {"count", it->count}});
    QJsonDocument doc(QJsonObject{{"pins", QJsonArray::fromStringList(pins)}, {"recent", usage}});
    auto bytes = doc.toJson(QJsonDocument::Compact);
    if (file.write(bytes) != bytes.size() || !file.flush())
        return false;
    const auto temporary = QFile::encodeName(file.fileName());
    file.close();
    if (file.error() != QFile::NoError || ::rename(temporary, QFile::encodeName(path)) != 0)
        return false;
    file.setAutoRemove(false);
    return true;
}

} // namespace tunix::search
