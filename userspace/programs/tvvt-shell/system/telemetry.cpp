// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <tunix/network_management.h>
#include <tunix/process_info.h>
#include "telemetry.hpp"

#include <QtConcurrent/QtConcurrentRun>
#include <QtCore/QElapsedTimer>
#include <QtCore/QFutureWatcher>
#include <QtCore/QTimer>
#include <arpa/inet.h>
#include <sys/statvfs.h>
#include <unistd.h>
#include <algorithm>
#include <cerrno>
#include <cstring>
#include <optional>

namespace tunix::shell {
namespace {

struct Stats {
    QList<tunix_cpu_sample> cpus;
    int busy = -1;
    qulonglong memory = 0;
    qulonglong available = 0;
};

Stats sample(const QList<tunix_cpu_sample>& previous) {
    Stats current;
    // The last count is a sizing hint. Rediscover a larger machine through
    // the same v4 query without imposing a userspace processor ceiling.
    current.cpus.resize(previous.size());
    tunix_system_info_v4 query{};
    query.version = 4;
    query.bytes = sizeof(query);
    for (;;) {
        query.capacity = current.cpus.size();
        query.rows = reinterpret_cast<uintptr_t>(current.cpus.data());
        if (tunix_system_query_v4(&query))
            return {};
        current.cpus.resize(query.online_cpus);
        if (query.count == query.online_cpus)
            break;
    }
    current.memory = query.managed_pages * query.page_bytes;
    current.available = query.available_pages * query.page_bytes;

    double busy = 0, idle = 0;
    for (qsizetype i = 0; i < std::min(previous.size(), current.cpus.size()); ++i) {
        const auto& p = previous[i];
        const auto& n = current.cpus.at(i);
        if (p.info.cpu != n.info.cpu || !(p.info.valid & n.info.valid & TU_CPU_MODES_VALID))
            continue;
        const auto& a = p.times;
        const auto& b = n.times;
        if (b.user_ns < a.user_ns || b.kernel_ns < a.kernel_ns || b.irq_ns < a.irq_ns ||
            b.idle_ns < a.idle_ns)
            continue;
        busy += double(b.user_ns - a.user_ns) + (b.kernel_ns - a.kernel_ns) + (b.irq_ns - a.irq_ns);
        idle += b.idle_ns - a.idle_ns;
    }
    if (busy + idle > 0)
        current.busy = qRound(100 * busy / (busy + idle));
    return current;
}

struct Link {
    tunix_net_record info{};
    QStringList ipv4;
    QStringList ipv6;
};

struct Inventory {
    qulonglong root = 0;
    qulonglong available = 0;
    QVariantList interfaces;
    int error = 0;
};

// IPv4 and IPv6 each have their own generation. Keep a single inspect-only
// descriptor for both walks and reject a changed attachment between them.
int interfaces(int fd, QVariantList& result) {
    using Key = QPair<quint64, quint64>;
    QMap<Key, Link> links;
    tunix_net_message page{};
    page.version = TUNIX_NET_VERSION;
    page.size = sizeof(page);
    page.operation = TU_NET_SNAPSHOT;
    do {
        if (tunix_network_management(fd, &page))
            return errno;
        if (page.count > std::size(page.records))
            return EPROTO;
        for (unsigned i = 0; i < page.count; ++i) {
            const auto& row = page.records[i];
            auto& link = links[{row.interface_id, row.attachment}];
            if (row.kind == TU_NET_LINK) {
                if (!memchr(row.name, 0, sizeof(row.name)))
                    return EPROTO;
                link.info = row;
            } else if (row.kind == TU_NET_ADDRESS) {
                char text[INET_ADDRSTRLEN];
                auto addr = htonl(row.address);
                if (inet_ntop(AF_INET, &addr, text, sizeof(text)))
                    link.ipv4.append(QString::fromLatin1(text));
            }
        }
    } while (page.cursor);

    page = {};
    page.version = TUNIX_NET_VERSION;
    page.size = sizeof(page);
    page.operation = TU_NET_IPV6;
    page.ipv6.operation = TU_NET_IPV6_SHOW;
    do {
        if (tunix_network_management(fd, &page))
            return errno;
        if (page.ipv6.count > std::size(page.ipv6.records))
            return EPROTO;
        for (unsigned i = 0; i < page.ipv6.count; ++i) {
            const auto& row = page.ipv6.records[i];
            // TU_NET_IPV6_SHOW encodes preferred addresses as state 2.
            if (row.kind != TU_NET_ADDRESS || (row.flags & 255) != 2)
                continue;
            auto link = links.find({row.interface_id, row.attachment});
            if (link == links.end())
                return EAGAIN;
            char text[INET6_ADDRSTRLEN];
            if (inet_ntop(AF_INET6, row.address, text, sizeof(text)))
                link->ipv6.append(QString::fromLatin1(text));
        }
    } while (page.cursor);

    for (const auto& link : std::as_const(links)) {
        const auto& row = link.info;
        if (row.kind != TU_NET_LINK)
            continue;
        // Keep 64-bit identities lossless in JS, including after a service restart.
        result.append(QVariantMap{{"id", QStringLiteral("%1/%2/%3")
                                             .arg(page.provider)
                                             .arg(row.interface_id)
                                             .arg(row.attachment)},
                                  {"name", QString::fromUtf8(row.name)},
                                  {"up", bool(row.flags & TUNIX_NET_UP)},
                                  {"loopback", bool(row.flags & TUNIX_NET_LOOPBACK)},
                                  {"mtu", row.mtu},
                                  {"ipv4", link.ipv4},
                                  {"ipv6", link.ipv6},
                                  {"rxFrames", qulonglong(row.received)},
                                  {"txFrames", qulonglong(row.transmitted)}});
    }
    return 0;
}

Inventory inventory() {
    Inventory result;
    struct statvfs root{};
    if (!statvfs("/", &root)) {
        result.root = root.f_blocks * root.f_frsize;
        result.available = root.f_bavail * root.f_frsize;
    }
    const int fd = tunix_network_management_open(TUNIX_NET_INSPECT);
    if (fd < 0) {
        result.error = errno;
    } else {
        result.error = interfaces(fd, result.interfaces);
        close(fd);
    }
    return result;
}

} // namespace

struct Telemetry::Reader {
    QTimer timer;
    QElapsedTimer lastInventory;
    QFutureWatcher<Stats> stats;
    QFutureWatcher<Inventory> links;
    QList<tunix_cpu_sample> previous;
    bool sampling = false;
    bool reading = false;

    explicit Reader(Telemetry& owner) {
        // One timer per engine. Service RPC and statvfs run independently
        // from CPU accounting. Workers capture values only, never QML state.
        QObject::connect(&stats, &QFutureWatcher<Stats>::finished, &owner, [this, &owner] {
            auto next = stats.result();
            previous = std::move(next.cpus);
            sampling = false;
            if (owner.cpuCount_ == previous.size() && owner.cpuPercent_ == next.busy &&
                owner.memoryBytes_ == next.memory && owner.availableBytes_ == next.available)
                return;
            owner.cpuCount_ = previous.size();
            owner.cpuPercent_ = next.busy;
            owner.memoryBytes_ = next.memory;
            owner.availableBytes_ = next.available;
            emit owner.sampleChanged();
        });
        QObject::connect(&links, &QFutureWatcher<Inventory>::finished, &owner, [this, &owner] {
            auto next = links.result();
            reading = false;
            if (owner.rootBytes_ != next.root || owner.rootAvailableBytes_ != next.available) {
                owner.rootBytes_ = next.root;
                owner.rootAvailableBytes_ = next.available;
                emit owner.sampleChanged();
            }
            if (owner.interfaces_ != next.interfaces || owner.networkError_ != next.error) {
                owner.interfaces_ = std::move(next.interfaces);
                owner.networkError_ = next.error;
                emit owner.interfacesChanged();
            }
        });
        QObject::connect(&timer, &QTimer::timeout, &owner, [this] { read(false); });
        timer.start(2000);
        read(true);
    }

    void read(bool force) {
        if (!sampling) {
            sampling = true;
            stats.setFuture(QtConcurrent::run(sample, previous));
        }
        // Enumerating network configuration synchronizes protocol owners.
        // Fetch on demand and periodically, never from the frame callback.
        if (!reading && (force || !lastInventory.isValid() || lastInventory.elapsed() >= 10000)) {
            reading = true;
            lastInventory.start();
            links.setFuture(QtConcurrent::run(inventory));
        }
    }
};

Telemetry::Telemetry(QObject* parent) : QObject(parent), reader_(new Reader(*this)) {}

Telemetry::~Telemetry() = default;

int Telemetry::interval() const {
    return reader_->timer.isActive() ? reader_->timer.interval() : 0;
}

void Telemetry::setInterval(int ms) {
    if (ms < 0 || ms == interval())
        return;
    if (ms)
        reader_->timer.start(ms);
    else
        reader_->timer.stop();
    emit intervalChanged();
}

void Telemetry::refresh() {
    reader_->read(true);
}

} // namespace tunix::shell
