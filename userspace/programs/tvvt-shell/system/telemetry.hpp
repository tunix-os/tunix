// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once

#include <QtCore/QObject>
#include <QtCore/QVariant>
#include <QtQml/qqmlregistration.h>
#include <memory>

namespace tunix::shell {

/**
 * One asynchronous read-only sampler per QML engine, shared across outputs.
 * Each refresh copies a complete observation before notifying QML. A delayed
 * network service cannot stall the event loop or build up a backlog of work.
 */
class Telemetry : public QObject {
    Q_OBJECT
    QML_ELEMENT
    QML_SINGLETON
    Q_PROPERTY(int interval READ interval WRITE setInterval NOTIFY intervalChanged)
    Q_PROPERTY(int cpuPercent READ cpuPercent NOTIFY sampleChanged)
    Q_PROPERTY(uint cpuCount READ cpuCount NOTIFY sampleChanged)
    Q_PROPERTY(qulonglong memoryBytes READ memoryBytes NOTIFY sampleChanged)
    Q_PROPERTY(qulonglong availableBytes READ availableBytes NOTIFY sampleChanged)
    Q_PROPERTY(qulonglong rootBytes READ rootBytes NOTIFY sampleChanged)
    Q_PROPERTY(qulonglong rootAvailableBytes READ rootAvailableBytes NOTIFY sampleChanged)
    Q_PROPERTY(QVariantList interfaces READ interfaces NOTIFY interfacesChanged)
    Q_PROPERTY(int networkError READ networkError NOTIFY interfacesChanged)

public:
    explicit Telemetry(QObject* parent = nullptr);
    ~Telemetry() override;

    /// Minimum sample spacing in milliseconds. Zero suspends automatic updates.
    int interval() const;
    void setInterval(int milliseconds);

    /// Busy share across CPU time deltas, or -1 until a valid interval exists.
    int cpuPercent() const {
        return cpuPercent_;
    }

    unsigned cpuCount() const {
        return cpuCount_;
    }

    /// Managed RAM and estimated capacity, including reclaimable cache.
    qulonglong memoryBytes() const {
        return memoryBytes_;
    }

    qulonglong availableBytes() const {
        return availableBytes_;
    }

    /// Root filesystem space available to an ordinary user. Zero total means unknown.
    qulonglong rootBytes() const {
        return rootBytes_;
    }

    qulonglong rootAvailableBytes() const {
        return rootAvailableBytes_;
    }

    /// Link records joined to addresses by interface and attachment identities.
    QVariantList interfaces() const {
        return interfaces_;
    }

    int networkError() const {
        return networkError_;
    }

    /// Request all counters and inventories now. Concurrent requests coalesce.
    Q_INVOKABLE void refresh();

signals:
    void intervalChanged();
    void sampleChanged();
    void interfacesChanged();

private:
    struct Reader;
    std::unique_ptr<Reader> reader_;
    int cpuPercent_ = -1;
    unsigned cpuCount_ = 0;
    qulonglong memoryBytes_ = 0;
    qulonglong availableBytes_ = 0;
    qulonglong rootBytes_ = 0;
    qulonglong rootAvailableBytes_ = 0;
    QVariantList interfaces_;
    int networkError_ = 0;
};

} // namespace tunix::shell
