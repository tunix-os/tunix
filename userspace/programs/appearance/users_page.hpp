// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include "admin_grant.hpp"
#include <QComboBox>
#include <QListWidget>

/// Edit ordinary local logins. The public account list is for presentation
/// only. user-srv rechecks the target and authorization before publication.
class UsersPage : public QWidget {
    AdminGrant grant_{TU_SETTINGS_USERS};
    QListWidget accounts_;
    QLineEdit login_, full_, password_, confirm_;
    QComboBox type_;
    QLabel message_, home_;
    QPushButton add_{"&New User"}, remove_{"&Remove User"}, save_{"&Apply"};
    bool unlocked_ = false, creating_ = false;

    void reload();
    void select();
    void controls();
    void submit(bool remove);
    void showEvent(QShowEvent*) override;
    void hideEvent(QHideEvent*) override;

public:
    UsersPage();
};
