// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "users_page.hpp"
#include <QFormLayout>
#include <QMessageBox>
#include <QSet>
#include <QRegularExpression>
#include <grp.h>
#include <pwd.h>
#include <unistd.h>
#include <cstring>

UsersPage::UsersPage() {
    auto* page = new QVBoxLayout(this);
    page->setContentsMargins(0, 0, 0, 0);
    page->addWidget(&grant_);
    auto* body = new QHBoxLayout;
    page->addLayout(body);
    auto* list = new QVBoxLayout;
    list->addWidget(&accounts_);
    list->addWidget(&add_);
    body->addLayout(list, 1);
    auto* form = new QFormLayout;
    form->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
    form->setVerticalSpacing(12);
    body->addLayout(form, 2);
    form->addRow("&Login name", &login_);
    form->addRow("&Full name", &full_);
    type_.addItems({"Standard", "Administrator"});
    form->addRow("Account &type", &type_);
    home_.setTextFormat(Qt::PlainText);
    form->addRow("Home", &home_);
    for (auto* input : {&password_, &confirm_}) {
        input->setEchoMode(QLineEdit::Password);
        input->setInputMethodHints(Qt::ImhHiddenText | Qt::ImhSensitiveData |
                                   Qt::ImhNoPredictiveText);
    }
    form->addRow("New &password", &password_);
    form->addRow("&Confirm", &confirm_);
    message_.setWordWrap(true);
    form->addRow(&message_);
    auto* actions = new QHBoxLayout;
    actions->addWidget(&remove_);
    actions->addStretch();
    actions->addWidget(&save_);
    save_.setDefault(true);
    form->addRow(actions);
    accounts_.setMinimumHeight(290);
    accounts_.setAccessibleName("Local users");
    connect(&grant_, &AdminGrant::editable, this, [this](bool on) {
        unlocked_ = on;
        if (!on) {
            password_.setText({});
            confirm_.setText({});
        }
        controls();
    });
    connect(&grant_, &AdminGrant::snapshot, this, [this] { reload(); });
    connect(&accounts_, &QListWidget::currentRowChanged, this, [this] { select(); });
    connect(&add_, &QPushButton::clicked, this, [this] {
        accounts_.setCurrentRow(-1);
        select();
        login_.setFocus();
    });
    connect(&login_, &QLineEdit::textChanged, this, [this] {
        if (creating_)
            home_.setText("/home/" + login_.text());
    });
    connect(&type_, &QComboBox::currentIndexChanged, this, [this] { controls(); });
    connect(&save_, &QPushButton::clicked, this, [this] { submit(false); });
    connect(&remove_, &QPushButton::clicked, this, [this] { submit(true); });
    controls();
}

void UsersPage::showEvent(QShowEvent*) {
    grant_.read();
}

void UsersPage::hideEvent(QHideEvent*) {
    grant_.retire();
    unlocked_ = false;
    select();
}

void UsersPage::reload() {
    QSignalBlocker guard(accounts_);
    const auto selected = login_.text();
    accounts_.clear();
    QSet<QString> admins;
    gid_t admin = gid_t(-1);
    if (const auto* group = getgrnam("admin")) {
        admin = group->gr_gid;
        for (auto** p = group->gr_mem; p && *p; ++p)
            admins.insert(QString::fromUtf8(*p));
    }
    int row = 0;
    setpwent();
    while (auto* user = getpwent()) {
        if (user->pw_uid && user->pw_uid < 1000)
            continue;
        const auto name = QString::fromUtf8(user->pw_name);
        const bool elevated = !user->pw_uid || user->pw_gid == admin || admins.contains(name);
        if (name == selected)
            row = accounts_.count();
        auto* item = new QListWidgetItem(QIcon::fromTheme("avatar-default"),
                                         name + (user->pw_uid == getuid() ? " (You)" : "") +
                                             (elevated ? "\nAdministrator" : "\nStandard"),
                                         &accounts_);
        item->setData(Qt::UserRole, name);
        item->setData(Qt::UserRole + 1, uint(user->pw_uid));
        item->setData(Qt::UserRole + 2, QString::fromUtf8(user->pw_gecos));
        item->setData(Qt::UserRole + 3, QString::fromUtf8(user->pw_dir));
        item->setData(Qt::UserRole + 4, elevated);
    }
    endpwent();
    accounts_.setCurrentRow(row);
    select();
}

void UsersPage::select() {
    const auto* item = accounts_.currentItem();
    creating_ = !item;
    login_.setText(item ? item->data(Qt::UserRole).toString() : QString());
    full_.setText(item ? item->data(Qt::UserRole + 2).toString() : QString());
    type_.setCurrentIndex(item && item->data(Qt::UserRole + 4).toBool());
    home_.setText(item ? item->data(Qt::UserRole + 3).toString() : "/home/");
    password_.setText({});
    confirm_.setText({});
    password_.setPlaceholderText(item ? "Leave blank to keep password" : "Required");
    save_.setText(item ? "&Apply" : "&Add User");
    controls();
}

void UsersPage::controls() {
    auto* item = accounts_.currentItem();
    const uint uid = item ? item->data(Qt::UserRole + 1).toUInt() : 0;
    const bool protectedAccount = !creating_ && (!uid || uid == getuid());
    const bool editable = unlocked_ && !protectedAccount;
    add_.setEnabled(unlocked_);
    login_.setEnabled(editable && creating_);
    full_.setEnabled(editable);
    password_.setEnabled(editable);
    confirm_.setEnabled(editable);
    type_.setEnabled(editable);
    save_.setEnabled(editable);
    remove_.setEnabled(editable && !creating_);
    message_.setText(
        protectedAccount
            ? "Root and your own account are protected here. Use passwd to change your password."
        : type_.currentIndex()
            ? "Administrators can use sudo and unlock system settings with their own password."
            : "Standard users can sign in and customize their desktop.");
}

void UsersPage::submit(bool remove) {
    if (!unlocked_ || !save_.isEnabled())
        return;
    static const QRegularExpression pattern("\\A[a-z_][a-z0-9_-]{0,31}\\z");
    if (!pattern.match(login_.text()).hasMatch()) {
        message_.setText(
            "Use up to 32 lowercase letters, digits, underscores or hyphens. Start with a letter or underscore.");
        return;
    }
    tunix_settings_request request{};
    auto& user = request.user;
    user.action = remove ? TU_ACCOUNT_REMOVE : creating_ ? TU_ACCOUNT_CREATE : TU_ACCOUNT_UPDATE;
    if (!creating_)
        user.uid = accounts_.currentItem()->data(Qt::UserRole + 1).toUInt();
    strcpy(user.name, login_.text().toLatin1().constData());
    if (remove) {
        if (creating_ ||
            QMessageBox::question(this, "Remove user",
                                  "Remove " + login_.text() +
                                      "? Their home folder and existing sessions will remain.",
                                  QMessageBox::Yes | QMessageBox::No,
                                  QMessageBox::No) != QMessageBox::Yes)
            return;
        if (!unlocked_)
            return;
    } else {
        auto full = full_.text().trimmed().toUtf8();
        if (full.size() >= qsizetype(sizeof(user.description)) || full.contains(':') ||
            full.contains('\0')) {
            message_.setText("Use a shorter full name without colons.");
            return;
        }
        if ((creating_ && password_.text().isEmpty()) || password_.text() != confirm_.text()) {
            message_.setText("Enter matching passwords.");
            return;
        }
        auto secret = password_.text().toUtf8();
        const bool fits = secret.size() < qsizetype(sizeof(user.secret)) && !secret.contains('\0');
        if (fits)
            memcpy(user.secret, secret.constData(), secret.size());
        explicit_bzero(secret.data(), secret.size());
        if (!fits) {
            message_.setText("Choose a shorter password.");
            return;
        }
        strcpy(user.description, full.constData());
        user.administrator = type_.currentIndex();
    }
    grant_.apply(request);
    explicit_bzero(&request, sizeof(request));
}
