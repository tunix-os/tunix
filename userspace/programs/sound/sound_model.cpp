// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "sound_model.hpp"
#include <QtCore/QSocketNotifier>
#include <QtCore/QFutureWatcher>
#include <QtCore/QTimer>
#include <QtConcurrent/QtConcurrentRun>
#include <cerrno>
#include <cstring>
#include <unistd.h>

namespace tunix::desktop {
namespace {
struct Change {
    tunix_audio_endpoint endpoint;
    unsigned direction, setting, value;
};

struct Snapshot {
    QList<tunix_audio_device> devices;
    int subscription = -1;
    int error{}, writeError{};

    ~Snapshot() {
        if (subscription >= 0)
            close(subscription);
    }
};

std::shared_ptr<Snapshot> query(bool subscribe, QList<Change> changes) {
    auto result = std::make_shared<Snapshot>();
    if (subscribe && (result->subscription = tunix_audio_watch()) < 0) {
        result->error = errno;
        return result;
    }
    // Publish exactly once against the chosen endpoint generation. An
    // uncertain mutation never follows a newly discovered default.
    for (const auto& c : changes)
        if (tunix_audio_set(c.endpoint, c.direction, c.setting, c.value) && !result->writeError)
            result->writeError = errno;
    tunix_audio_endpoint cursor{};
    tunix_audio_device device;
    while (!tunix_audio_next(&cursor, &device))
        result->devices.append(device);
    if (errno != ENOENT)
        result->error = errno;
    return result;
}
} // namespace

struct SoundModel::Reader {
    SoundModel& model;
    QFutureWatcher<std::shared_ptr<Snapshot>> future;
    QTimer retry;
    QSocketNotifier* notifier{};
    QList<Change> pending;
    bool busy{}, dirty{};

    explicit Reader(SoundModel& owner) : model(owner) {
        retry.setSingleShot(true);
        connect(&retry, &QTimer::timeout, &model, [this] { refresh(); });
        connect(&future, &QFutureWatcherBase::finished, &model, [this] { completed(); });
        refresh();
    }

    ~Reader() {
        disconnect();
    }

    void disconnect() {
        if (notifier) {
            notifier->setEnabled(false);
            close(notifier->socket());
            notifier->deleteLater();
            notifier = nullptr;
        }
    }

    void refresh() {
        if (busy) {
            dirty = true;
            return;
        }
        retry.stop();
        dirty = false;
        busy = true;
        auto edits = std::move(pending);
        pending.clear();
        future.setFuture(QtConcurrent::run(query, !notifier, std::move(edits)));
    }

    void completed() {
        auto result = future.result();
        busy = false;
        if (result->error) {
            disconnect();
            model.devices_.clear();
            model.error_ = "Audio unavailable. Retrying…";
            pending.clear();
            retry.start(3000);
            emit model.updated();
            return;
        }
        if (result->subscription >= 0) {
            notifier = new QSocketNotifier(result->subscription, QSocketNotifier::Read, &model);
            result->subscription = -1;
            connect(notifier, &QSocketNotifier::activated, &model, [this] {
                const auto status = tunix_audio_changed(notifier->socket());
                if (status < 0)
                    disconnect();
                if (status)
                    refresh();
            });
        }
        model.devices_ = std::move(result->devices);
        model.error_ = result->writeError
                           ? QString("Audio change failed (%1).").arg(result->writeError)
                           : QString{};
        emit model.updated();
        if (dirty)
            refresh();
    }
};

SoundModel::SoundModel(QObject* parent)
    : QObject(parent), reader_(std::make_unique<Reader>(*this)) {}

SoundModel::~SoundModel() = default;

const tunix_audio_device* SoundModel::selected(unsigned direction) const {
    for (const auto& d : devices_)
        if (d.direction == direction && (d.flags & TU_AUDIO_DEFAULT))
            return &d;
    return nullptr;
}

bool SoundModel::recording() const {
    for (const auto& d : devices_)
        if (d.direction == TU_AUDIO_CAPTURE && (d.flags & TU_AUDIO_RUNNING))
            return true;
    return false;
}

void SoundModel::apply(const tunix_audio_device& d, unsigned setting, unsigned value) {
    // Keep the newest value of a slider while an earlier write is in flight.
    auto& pending = reader_->pending;
    if (!pending.empty()) {
        auto& c = pending.back();
        if (c.setting == setting && c.direction == d.direction &&
            c.endpoint.provider == d.endpoint.provider && c.endpoint.id == d.endpoint.id) {
            if (setting == TU_AUDIO_TOGGLE_MUTE)
                pending.removeLast();
            else if (setting == TU_AUDIO_RAISE || setting == TU_AUDIO_LOWER)
                c.value = qMin(1000000u, c.value + value);
            else
                c.value = value;
            return;
        }
    }
    pending.append(Change{d.endpoint, d.direction, setting, value});
    reader_->refresh();
}

void SoundModel::stopRecording() {
    tunix_audio_device empty{};
    empty.direction = TU_AUDIO_CAPTURE;
    apply(empty, TU_AUDIO_STOP_RECORDINGS, 0);
}

} // namespace tunix::desktop
