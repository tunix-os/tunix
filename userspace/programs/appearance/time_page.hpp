// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include "admin_grant.hpp"
#include <QCheckBox>
#include <QComboBox>
#include <QDateTimeEdit>
#include <QTimeZone>

/// A civil-time editor. Only the explicit manual-step checkbox can cause a
/// clock adjustment. Changing zone or notation alone preserves the instant.
class TimePage : public QWidget {
    AdminGrant grant_{TU_SETTINGS_TIME};
    QLabel preview_, supervision_, error_;
    QComboBox zone_, format_;
    QLineEdit server_;
    QCheckBox automatic_{"Synchronize with a &network time server"};
    QCheckBox manual_{"Set the date and time &manually"};
    QDateTimeEdit civil_;
    QPushButton apply_{"&Apply"};
    QTimer tick_;
    bool unlocked_ = false, supervised_ = false, managed_ = false;
    QTimeZone selected_;

    void controls();
    void refresh();
    void selectZone();
    void apply();
    void showEvent(QShowEvent*) override;
    void hideEvent(QHideEvent*) override;

public:
    explicit TimePage(std::function<void()> changed);
};
