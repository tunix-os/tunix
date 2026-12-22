// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include "catalog.hpp"
#include "launcher_preferences.hpp"

namespace tunix::search {

struct Hit {
    qsizetype index;
    int rank;
    bool local;
};

/// Keep the full names in the shared catalog. Sorting and filtering need
/// only an index and score for each hit, even for very large directories.
struct Results {
    Snapshot catalog;
    QList<Entry> extra;
    QList<Hit> hits;
    QString needle;
    QString message;

    const Entry& at(int row) const {
        const auto& hit = hits.at(row);
        return hit.local ? extra.at(hit.index) : catalog->entries.at(hit.index);
    }
};

struct Query {
    QString text;
    Snapshot catalog;
    Preferences preferences;
    QList<Entry> windows;
    QList<Entry> workspaces;
    Stop cancelled;
};

/// Return an absolute parent ending in slash for path queries, or empty.
/// Resolution of symlinks and '..' belongs to the filesystem.
QString parentPath(const QString& text);

/// Pure matching over immutable inputs. Safe on a worker thread.
Results search(const Query& query);

} // namespace tunix::search
