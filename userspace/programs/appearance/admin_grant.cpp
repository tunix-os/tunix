// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "admin_grant.hpp"
#include <QHBoxLayout>
#include <QIcon>
#include <QVBoxLayout>
#include <tunix.h>
#include <tunix/ipc.h>
#include <tunix/login.h>
#include <tunix/service.h>
#include <sys/socket.h>
#include <unistd.h>
#include <cerrno>
#include <cstring>
#include <ctime>

namespace {
// Only send a password to the account provider that the active physical
// login obtained from the kernel. A listener replacement requires a new grant.
int connectUsers(int& fd) {
    const long scope = tunix_syscall6(TU_LOGIN_CONTROL, TU_LOGIN_DESKTOP_USERS, 0, 0, 0, 0, 0);
    if (scope < 0)
        return int(-scope);
    tunix_service_endpoint endpoint{};
    int error = tunix_service_query(scope, &endpoint) ? errno : 0;
    if (!error && (endpoint.uid || !endpoint.instance))
        error = EPERM;
    if (!error) {
        fd = tunix_service_connect(scope, "users", SOCK_NONBLOCK | SOCK_CLOEXEC);
        if (fd < 0)
            error = errno;
    }
    close(scope);
    if (error)
        return error;
    tunix_login_peer peer{};
    socklen_t bytes = sizeof(peer);
    if (getsockopt(fd, SOL_SOCKET, TUNIX_SO_LOGIN_PEER, &peer, &bytes) || bytes != sizeof(peer) ||
        peer.version != TUNIX_LOGIN_VERSION || peer.size != sizeof(peer) || peer.uid ||
        peer.pid != endpoint.pid || peer.process != endpoint.instance)
        return EPERM;
    return 0;
}
} // namespace

AdminGrant::AdminGrant(tunix_settings_scope scope) : scope_(scope) {
    auto* layout = new QVBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);
    auto* bar = new QHBoxLayout;
    layout->addLayout(bar);
    message_.setTextFormat(Qt::PlainText);
    message_.setWordWrap(true);
    bar->addWidget(&message_, 1);
    bar->addWidget(&action_);
    auto* prompt = new QHBoxLayout;
    layout->addLayout(prompt);
    password_.setPlaceholderText("Your account password");
    password_.setAccessibleName("Administrator password");
    password_.setEchoMode(QLineEdit::Password);
    password_.setInputMethodHints(Qt::ImhHiddenText | Qt::ImhSensitiveData |
                                  Qt::ImhNoPredictiveText);
    prompt->addWidget(&password_);
    prompt->addWidget(&cancel_);
    timeout_.setSingleShot(true);
    connect(&action_, &QPushButton::clicked, this, &AdminGrant::activate);
    connect(&password_, &QLineEdit::returnPressed, this, &AdminGrant::activate);
    connect(&cancel_, &QPushButton::clicked, this, &AdminGrant::read);
    connect(&ready_, &QSocketNotifier::activated, this, &AdminGrant::receive);
    connect(&timeout_, &QTimer::timeout, this,
            [this] { finish(unlocked_ ? ESTALE : ETIMEDOUT, pending_ == TU_SETTINGS_APPLY); });
    lock();
}

AdminGrant::~AdminGrant() {
    retire();
}

void AdminGrant::retire() {
    timeout_.stop();
    ready_.setEnabled(false);
    if (fd_ >= 0)
        ::close(fd_);
    fd_ = -1;
    pending_ = 0;
    unlocked_ = false;
    password_.setText({});
}

void AdminGrant::lock() {
    retire();
    password_.hide();
    cancel_.hide();
    reload_ = false;
    action_.setText("&Unlock");
    action_.setIcon(QIcon::fromTheme("changes-allow"));
    action_.setEnabled(true);
    emit editable(false);
}

void AdminGrant::read() {
    lock();
    tunix_settings_request request{};
    issue(TU_SETTINGS_READ, request);
}

void AdminGrant::activate() {
    if (pending_)
        return;
    if (unlocked_ || reload_)
        return read();
    if (getuid() && password_.isHidden()) {
        message_.setText("Authenticate with your own administrator account.");
        action_.setText("A&uthorize");
        password_.show();
        cancel_.show();
        password_.setFocus();
        return;
    }
    tunix_settings_request request{};
    auto password = password_.text().toUtf8();
    password_.setText({}); // Drop undo history too.
    if (password.size() >= qsizetype(sizeof(request.password)) || password.contains('\0')) {
        explicit_bzero(password.data(), password.size());
        message_.setText("Enter a valid account password.");
        return;
    }
    memcpy(request.password, password.constData(), password.size());
    explicit_bzero(password.data(), password.size());
    password_.hide();
    cancel_.hide();
    issue(TU_SETTINGS_UNLOCK, request);
    explicit_bzero(&request, sizeof(request));
}

void AdminGrant::apply(tunix_settings_request& request) {
    if (unlocked_ && !pending_)
        issue(TU_SETTINGS_APPLY, request);
}

void AdminGrant::issue(unsigned operation, tunix_settings_request& request) {
    pending_ = operation;
    unlocked_ = false;
    emit editable(false);
    action_.setEnabled(false);
    message_.setText(operation == TU_SETTINGS_APPLY  ? "Applying changes…"
                     : operation == TU_SETTINGS_READ ? "Reading system settings…"
                                                     : "Checking authorization…");
    if (operation != TU_SETTINGS_APPLY) {
        if (int error = connectUsers(fd_))
            return finish(error);
        ready_.setSocket(fd_);
    }
    request.version = TUNIX_SETTINGS_V1;
    request.size = sizeof(request);
    request.operation = operation;
    request.scope = scope_;
    request.sequence = operation == TU_SETTINGS_APPLY ? 2 : 1;
    const auto sent = send(fd_, &request, sizeof(request), MSG_NOSIGNAL | MSG_DONTWAIT);
    if (sent != sizeof(request))
        return finish(sent < 0 ? errno : EIO);
    ready_.setEnabled(true);
    timeout_.start(15000);
}

void AdminGrant::receive() {
    tunix_settings_reply reply{};
    const auto bytes = recv(fd_, &reply, sizeof(reply), MSG_DONTWAIT | MSG_TRUNC);
    if (bytes < 0 && (errno == EINTR || errno == EAGAIN))
        return;
    const bool applied = pending_ == TU_SETTINGS_APPLY;
    if (!pending_)
        return finish(ESTALE);
    if (bytes != sizeof(reply) || reply.version != TUNIX_SETTINGS_V1 ||
        reply.size != sizeof(reply) || reply.sequence != (applied ? 2u : 1u) || reply.error < 0 ||
        reply.time.zone[sizeof(reply.time.zone) - 1] ||
        reply.time.server[sizeof(reply.time.server) - 1])
        return finish(ECONNRESET, applied);
    if (reply.error)
        return finish(reply.error, reply.status & TU_SETTINGS_RELOAD);

    if (pending_ == TU_SETTINGS_UNLOCK) {
        timespec now{};
        if (clock_gettime(CLOCK_MONOTONIC, &now))
            return finish(errno);
        const uint64_t ns = uint64_t(now.tv_sec) * 1000000000 + now.tv_nsec;
        if (!(reply.status & TU_SETTINGS_ADMIN) || reply.until <= ns)
            return finish(ESTALE);
        pending_ = 0;
        unlocked_ = true;
        timeout_.start(std::chrono::milliseconds((reply.until - ns) / 1000000));
        action_.setText("&Lock");
        action_.setIcon(QIcon::fromTheme("changes-prevent"));
        action_.setEnabled(true);
        message_.setText("Unlocked for one change. Apply or lock to finish.");
    } else {
        lock();
        const bool admin = reply.status & TU_SETTINGS_ADMIN;
        action_.setEnabled(admin);
        message_.setText(!admin    ? "Only administrators can change system settings."
                         : applied ? "System settings saved. Locked."
                                   : "Unlock to change settings for all users.");
    }
    emit snapshot(reply, applied);
    emit editable(unlocked_);
}

void AdminGrant::finish(int error, bool uncertain) {
    const unsigned operation = pending_;
    lock();
    reload_ = uncertain || operation == TU_SETTINGS_READ || operation == TU_SETTINGS_APPLY;
    if (reload_) {
        action_.setText("&Reload");
        action_.setIcon(QIcon::fromTheme("view-refresh"));
    }
    if (uncertain)
        message_.setText(QString("Changes may be incomplete (%1). Reload to check.").arg(error));
    else if (error == ESTALE)
        message_.setText(reload_ ? "Authorization expired or settings changed. Reload to continue."
                                 : "Authorization expired. Unlock again.");
    else if (error == EACCES && operation == TU_SETTINGS_UNLOCK)
        message_.setText("Authentication failed. Try unlocking again.");
    else if (error == EAGAIN || error == EBUSY)
        message_.setText("Please wait before trying again.");
    else if (error == EPERM)
        message_.setText("An active local administrator login is required.");
    else
        message_.setText(QString("Cannot update system settings. %1 (%2)")
                             .arg(QString::fromLocal8Bit(strerror(error)))
                             .arg(error));
}
