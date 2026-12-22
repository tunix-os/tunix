// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once

#include "catalog.hpp"
#include <QFutureWatcher>
#include <QSocketNotifier>
#include <QTimer>

namespace tunix::search {

/// Own one replaceable traversal and one debounce timer. The application
/// index spans openings. A file scan is retired as soon as its path changes.
class Scanner : public QObject {
    Q_OBJECT
public:
    explicit Scanner(QObject* parent = nullptr);
    ~Scanner() override;
    void request(const QString& path, bool force = false);
    void clear();

    Snapshot snapshot() const {
        return published_;
    }

signals:
    void updated();

private:
    QString location_;
    bool requested_ = false;
    Stop running_;
    Snapshot published_;
    QTimer debounce_;
    QFutureWatcher<Snapshot> worker_;
    std::unique_ptr<QSocketNotifier> notifier_;

    void start();
    void publish();
};

} // namespace tunix::search
