// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once

#include <QList>
#include <QString>
#include <atomic>
#include <memory>

namespace tunix::search {

enum class Kind { App, Window, Command, Calculator, Setting, Folder, File, Workspace, Power };

/// Immutable after publication. Targets are desktop IDs, file basenames,
/// window snapshot indices or stable workspace IDs, never shell fragments.
struct Entry {
    Kind kind;
    QString title;
    QString subtitle;
    QString icon;
    QString target;
    QString folded;
    QString aliases;

    Entry(Kind kind, QString title, QString subtitle, QString icon, QString target,
          QString keywords = {});
};

/// A scan installs watches before reading. Changes arriving while the worker
/// is busy remain queued for the UI thread, including overflow notifications.
struct Catalog {
    Catalog();
    ~Catalog();
    Catalog(const Catalog&) = delete;
    Catalog& operator=(const Catalog&) = delete;

    QList<Entry> entries;
    QString location;
    QString error;
    int descriptor;
    bool watched = true;

    /// Build the alphabetical tie-breaker before publication, once per scan.
    void order();

    /// Drain one notification batch, returning true if a fresh scan is due.
    bool changed() const;
};

using Snapshot = std::shared_ptr<const Catalog>;
using Stop = std::shared_ptr<std::atomic_bool>;

/// Run on a worker. A replaced request can abandon a large traversal.
Snapshot applications(const Stop& cancelled);
/// Enumerate only the current directory. The location includes its final slash.
Snapshot directory(const QString& location, const Stop& cancelled);

} // namespace tunix::search
