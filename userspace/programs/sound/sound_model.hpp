// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once

#include <tunix/audio_control.h>
#include <QtCore/QObject>
#include <QtCore/QString>
#include <QtCore/QList>
#include <memory>

namespace tunix::desktop {

/** A single event-driven view shared by all shell outputs. The settings
 * client uses the same code. Subscriptions never grant sample access.
 */
class SoundModel : public QObject {
    Q_OBJECT
public:
    explicit SoundModel(QObject* parent = nullptr);
    ~SoundModel() override;

    const QList<tunix_audio_device>& devices() const {
        return devices_;
    }

    const tunix_audio_device* selected(unsigned direction) const;

    QString error() const {
        return error_;
    }

    bool recording() const;
    void apply(const tunix_audio_device& device, unsigned setting, unsigned value);
    void stopRecording();

signals:
    void updated();

private:
    struct Reader;
    std::unique_ptr<Reader> reader_;
    QList<tunix_audio_device> devices_;
    QString error_;
};

} // namespace tunix::desktop
