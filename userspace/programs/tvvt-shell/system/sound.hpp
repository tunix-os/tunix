// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once

#include "sound_model.hpp"
#include <QtQml/qqmlregistration.h>

namespace tunix::shell {
/// One live subscription for the whole shell, including secondary panels.
class Sound : public desktop::SoundModel {
    Q_OBJECT
    QML_ELEMENT
    QML_SINGLETON
    Q_PROPERTY(bool available READ available NOTIFY controlsChanged)
    Q_PROPERTY(bool microphone READ recording NOTIFY controlsChanged)
    Q_PROPERTY(bool muted READ muted NOTIFY controlsChanged)
    Q_PROPERTY(int volume READ volume NOTIFY controlsChanged)
    Q_PROPERTY(QString device READ device NOTIFY controlsChanged)

public:
    explicit Sound(QObject* parent = nullptr) : SoundModel(parent) {
        connect(this, &SoundModel::updated, this, &Sound::controlsChanged);
    }

    bool available() const {
        return selected(TU_AUDIO_PLAYBACK);
    }

    bool muted() const {
        const auto* d = selected(TU_AUDIO_PLAYBACK);
        return d && (d->flags & TU_AUDIO_MUTED);
    }

    int volume() const {
        const auto* d = selected(TU_AUDIO_PLAYBACK);
        return d ? int((d->volume + 5000) / 10000) : 0;
    }

    QString device() const {
        const auto* d = selected(TU_AUDIO_PLAYBACK);
        return d ? QString::fromUtf8(d->name) : QString{};
    }

    Q_INVOKABLE void toggle() {
        if (const auto* d = selected(TU_AUDIO_PLAYBACK))
            apply(*d, TU_AUDIO_TOGGLE_MUTE, 0);
    }

    /// Absolute percent for the active playback endpoint. Pending slider writes coalesce.
    Q_INVOKABLE void setVolume(int percent) {
        if (const auto* d = selected(TU_AUDIO_PLAYBACK))
            apply(*d, TU_AUDIO_VOLUME, qBound(0, percent, 100) * 10000);
    }

    Q_INVOKABLE void step(int delta) {
        if (const auto* d = selected(TU_AUDIO_PLAYBACK))
            apply(*d, delta > 0 ? TU_AUDIO_RAISE : TU_AUDIO_LOWER,
                  qAbs(qBound(-100, delta, 100)) * 10000);
    }

    Q_INVOKABLE void revoke() {
        stopRecording();
    }

signals:
    void controlsChanged();
};
} // namespace tunix::shell
