// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once

#include "sound_model.hpp"
#include <QtWidgets/QtWidgets>

/// Live session controls, separate from Appearance's saved preferences.
class SoundPage : public QWidget {
    tunix::desktop::SoundModel model_;
    QLabel* status_;
    QPushButton* revoke_;

    void group(QVBoxLayout* layout, unsigned direction, const char* title) {
        auto* group = new QGroupBox(title);
        auto* form = new QFormLayout(group);
        auto* devices = new QComboBox;
        auto* detail = new QLabel;
        auto* gain = new QSlider(Qt::Horizontal);
        auto* percentage = new QLabel;
        auto* mute = new QCheckBox(direction == TU_AUDIO_CAPTURE ? "Mute input" : "Mute output");
        auto* levels = new QHBoxLayout;
        gain->setRange(0, 100);
        gain->setTracking(false);
        levels->addWidget(gain);
        levels->addWidget(percentage);
        form->addRow("Default device", devices);
        form->addRow(detail);
        form->addRow("Volume", levels);
        form->addRow(mute);
        layout->addWidget(group);

        connect(devices, &QComboBox::activated, this, [this, devices](int row) {
            const int index = devices->itemData(row).toInt();
            if (row >= 0 && index >= 0 && index < model_.devices().size())
                model_.apply(model_.devices()[index], TU_AUDIO_DEFAULT_ROUTE, 1);
        });
        connect(gain, &QSlider::sliderMoved, this,
                [percentage](int n) { percentage->setText(QString::number(n) + "%"); });
        connect(gain, &QSlider::valueChanged, this, [this, direction](int n) {
            if (auto* d = model_.selected(direction))
                model_.apply(*d, TU_AUDIO_VOLUME, n * 10000);
        });
        connect(mute, &QCheckBox::clicked, this, [this, direction](bool muted) {
            if (auto* d = model_.selected(direction))
                model_.apply(*d, TU_AUDIO_MUTE, muted);
        });
        connect(&model_, &tunix::desktop::SoundModel::updated, group, [=, this] {
            QSignalBlocker silent(gain);
            devices->clear();
            for (int i = 0; i < model_.devices().size(); ++i) {
                const auto& d = model_.devices()[i];
                if (d.direction != direction)
                    continue;
                devices->addItem(QString::fromUtf8(d.name), i);
                if (d.flags & TU_AUDIO_DEFAULT)
                    devices->setCurrentIndex(devices->count() - 1);
            }
            const auto* current = model_.selected(direction);
            group->setEnabled(current != nullptr);
            if (!current) {
                detail->setText("No connected device");
                percentage->clear();
                mute->setChecked(false);
                gain->setValue(0);
                return;
            }
            detail->setText(QString("%1 Hz    •    %2 channels    •    %3 frames per period")
                                .arg(current->format.rate)
                                .arg(current->format.channels)
                                .arg(current->period));
            if (!gain->isSliderDown()) {
                gain->setValue((current->volume + 5000) / 10000);
                percentage->setText(QString::number(gain->value()) + "%");
            }
            mute->setChecked(current->flags & TU_AUDIO_MUTED);
        });
        group->setEnabled(false);
    }

public:
    SoundPage() {
        auto* layout = new QVBoxLayout(this);
        layout->setContentsMargins(0, 0, 0, 0);
        auto* note =
            new QLabel("Volume and mute change immediately. New streams use the selected device.");
        note->setWordWrap(true);
        layout->addWidget(note);
        group(layout, TU_AUDIO_PLAYBACK, "Output");
        group(layout, TU_AUDIO_CAPTURE, "Input");
        status_ = new QLabel("Connecting…");
        status_->setWordWrap(true);
        layout->addWidget(status_);
        revoke_ = new QPushButton("Stop microphone access for this login");
        revoke_->setEnabled(false);
        layout->addWidget(revoke_);
        connect(revoke_, &QPushButton::clicked, &model_,
                &tunix::desktop::SoundModel::stopRecording);
        connect(&model_, &tunix::desktop::SoundModel::updated, this, [this] {
            const bool active = model_.recording();
            revoke_->setEnabled(active);
            status_->setText(!model_.error().isEmpty() ? model_.error()
                             : active                  ? "Microphone access granted."
                                                       : "No open recording streams.");
        });
    }
};
