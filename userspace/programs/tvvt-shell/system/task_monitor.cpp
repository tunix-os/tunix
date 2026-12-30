// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "task_monitor.hpp"

#include <tunix/process_info.h>
#include <QtConcurrent/QtConcurrentRun>
#include <QtCore/QFutureWatcher>
#include <QtCore/QTimer>
#include <algorithm>
#include <cstring>

namespace tunix::shell {
namespace {

struct Usage {
    uint64_t stamp, runtime;
};

struct Task {
    int pid;
    QString name;
    double cpu;
    qint64 rss;
};

struct Snapshot {
    QHash<quint64, Usage> times;
    QVariantList rows;
    bool failed = false;
};

Snapshot observe(const QHash<quint64, Usage>& previous) {
    Snapshot next;
    QList<Task> tasks;
    struct tunix_process_query_v2 page{};
    page.version = TU_PROCESS_INFO_VERSION_2;
    page.bytes = sizeof(page);
    for (;;) {
        if (tunix_process_query_v2(&page)) {
            next.failed = true;
            return next;
        }
        if (!page.count)
            break;
        for (unsigned i = 0; i < page.count; ++i) {
            const auto& row = page.records[i];
            const auto& p = row.base;
            if (p.state == TU_PROCESS_ZOMBIE)
                continue;
            double percent = -1;
            if (p.valid & TU_PROCESS_TIME_VALID) {
                // PID reuse must never charge the previous task's CPU time.
                auto old = previous.constFind(p.incarnation);
                if (old != previous.cend() && p.sampled_ns > old->stamp &&
                    p.scheduled_ns >= old->runtime)
                    percent = 100.0 * (p.scheduled_ns - old->runtime) / (p.sampled_ns - old->stamp);
                next.times.insert(p.incarnation, Usage{p.sampled_ns, p.scheduled_ns});
            }
            auto name = p.valid & TU_PROCESS_NAME_VALID
                            ? QString::fromUtf8(p.name, strnlen(p.name, sizeof(p.name)))
                            : QStringLiteral("—");
            tasks.append(Task{p.pid, name, percent,
                              (p.valid & TU_PROCESS_RSS_VALID) ? qint64(row.resident_bytes) : -1});
        }
    }

    // Inspect the entire authorized snapshot. Only the visible ranking is bounded.
    auto end = tasks.begin() + std::min<qsizetype>(tasks.size(), 8);
    std::partial_sort(tasks.begin(), end, tasks.end(), [](const Task& a, const Task& b) {
        if (a.cpu != b.cpu)
            return a.cpu > b.cpu;
        if (a.rss != b.rss)
            return a.rss > b.rss;
        return a.pid < b.pid;
    });
    for (auto it = tasks.begin(); it != end; ++it)
        next.rows.append(
            QVariantMap{{"pid", it->pid}, {"name", it->name}, {"cpu", it->cpu}, {"rss", it->rss}});
    return next;
}

} // namespace

struct TaskMonitor::Reader {
    QFutureWatcher<Snapshot> watcher;
    QTimer timer;
    QHash<quint64, Usage> previous;

    void read() {
        // No captured QObject. Closing the popup can drop a pending result.
        watcher.setFuture(QtConcurrent::run(observe, previous));
    }
};

TaskMonitor::TaskMonitor(QObject* parent) : QObject(parent), reader_(new Reader) {
    reader_->timer.setSingleShot(true);
    connect(&reader_->timer, &QTimer::timeout, this, [this] { reader_->read(); });
    connect(&reader_->watcher, &QFutureWatcher<Snapshot>::finished, this, [this] {
        auto result = reader_->watcher.result();
        reader_->previous = std::move(result.times);
        rows_ = std::move(result.rows);
        failed_ = result.failed;
        reader_->timer.start(1000);
        emit changed();
    });
    reader_->read();
}

TaskMonitor::~TaskMonitor() = default;

} // namespace tunix::shell
