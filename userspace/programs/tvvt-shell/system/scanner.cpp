// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "scanner.hpp"
#include <QtConcurrent/QtConcurrentRun>
#include <QElapsedTimer>

namespace tunix::search {

Scanner::Scanner(QObject* parent) : QObject(parent) {
    debounce_.setSingleShot(true);
    connect(&debounce_, &QTimer::timeout, this, &Scanner::start);
    connect(&worker_, &QFutureWatcher<Snapshot>::finished, this, &Scanner::publish);
}

Scanner::~Scanner() {
    clear();
}

void Scanner::clear() {
    requested_ = false;
    if (running_)
        running_->store(true, std::memory_order_relaxed);
    debounce_.stop();
    notifier_.reset();
    published_.reset();
    location_.clear();
}

void Scanner::request(const QString& path, bool force) {
    if (!requested_ || location_ != path) {
        clear();
        location_ = path;
        requested_ = true;
    } else if (!force && (running_ || published_)) {
        // An unwatched snapshot is still valid for the current request.
        // Retry it on explicit refresh or reopen, never from updated().
        return;
    }
    start();
}

void Scanner::start() {
    if (running_)
        return;
    debounce_.stop();
    // The new scan establishes watches before reading the directories.
    // The old view stays usable until publication, without another listener.
    notifier_.reset();
    running_ = std::make_shared<std::atomic_bool>(false);
    worker_.setFuture(QtConcurrent::run([path = location_, stop = running_] {
        QElapsedTimer elapsed;
        elapsed.start();
        auto result = path.isEmpty() ? applications(stop) : directory(path, stop);
        if (result && qEnvironmentVariableIsSet("TUNIX_LAUNCHER_TRACE"))
            qInfo("LAUNCHER index=%s entries=%lld us=%lld", path.isEmpty() ? "apps" : "files",
                  static_cast<long long>(result->entries.size()), elapsed.nsecsElapsed() / 1000);
        return result;
    }));
}

void Scanner::publish() {
    const bool cancelled = running_->load(std::memory_order_relaxed);
    running_.reset();
    // Take even a cancelled result so QFuture cannot retain a large snapshot.
    auto result = worker_.future().takeResult();
    if (!cancelled && requested_) {
        published_ = std::move(result);
        if (published_->descriptor >= 0) {
            notifier_ =
                std::make_unique<QSocketNotifier>(published_->descriptor, QSocketNotifier::Read);
            connect(notifier_.get(), &QSocketNotifier::activated, this, [this] {
                // Keep showing the previous immutable rows during a burst.
                // A periodic opportunity to refresh prevents starvation.
                if (published_->changed() && !debounce_.isActive())
                    debounce_.start(100);
            });
        }
    }
    if (cancelled && requested_)
        start();
    else if (!cancelled)
        emit updated();
}
} // namespace tunix::search
