// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "widget_view.hpp"
#include "widget_channel.hpp"

#include <QCoreApplication>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMouseEvent>
#include <QPainter>
#include <QPointer>
#include <QProcess>
#include <QQuickWindow>
#include <QSocketNotifier>
#include <fcntl.h>
#include <sys/mman.h>

namespace tunix::shell {
using namespace tunix::widget;

// Queued signals and process exits are scoped to the connection object.
// Deleting a candidate cannot deliver a late frame to another generation.
class WidgetProcess : public QObject {
public:
    QString diagnostic;

    explicit WidgetProcess(WidgetView* view) : view_(view) {}

    ~WidgetProcess() override {
        if (socket_ >= 0) {
            read_->setEnabled(false);
            close(socket_);
        }
        if (pixels_ != MAP_FAILED)
            munmap(pixels_, size_);
        // QProcess destruction waits for exit. Let the event loop reap it
        // instead, even if user code has stopped dispatching Qt events.
        if (child_) {
            child_->disconnect(this);
            if (child_->state() == QProcess::NotRunning)
                child_->deleteLater();
            else {
                connect(child_, &QProcess::finished, child_, &QObject::deleteLater);
                child_->kill();
            }
        }
    }

    bool start(const QString& source, int access) {
        int pair[2];
        if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, pair))
            return false;
        socket_ = pair[0];
        read_ = new QSocketNotifier(socket_, QSocketNotifier::Read, this);
        connect(read_, &QSocketNotifier::activated, this, &WidgetProcess::receive);
        child_ = new QProcess();
        auto env = QProcessEnvironment::systemEnvironment();
        for (auto key : {"WAYLAND_SOCKET", "WAYLAND_DISPLAY", "TVVT_PANEL_RECOVERY",
                         "TUNIX_PANEL_PROFILE", "TUNIX_LAUNCHER_TRACE", "QSG_RHI_BACKEND"})
            env.remove(key);
        env.insert("QT_QUICK_BACKEND", "software");
        child_->setProcessEnvironment(env);
        child_->setStandardInputFile(QProcess::nullDevice());
        child_->setStandardOutputFile(QProcess::nullDevice());
        child_->setStandardErrorFile(QProcess::nullDevice());
        // The child modifier runs after stdio remapping and before Qt marks
        // everything from fd 4 up CLOEXEC. Only the private socket survives.
        child_->setUnixProcessParameters({QProcess::UnixProcessFlag::ResetSignalHandlers |
                                              QProcess::UnixProcessFlag::CloseFileDescriptors,
                                          channel + 1});
        child_->setChildProcessModifier([fd = pair[1]] {
            if (dup2(fd, channel) < 0 || fcntl(channel, F_SETFD, 0) < 0)
                _exit(127);
        });
        connect(child_, &QProcess::finished, this, &WidgetProcess::fail);
        connect(child_, &QProcess::errorOccurred, this, &WidgetProcess::fail);
        child_->start("/usr/libexec/tvvt-widget-host", {source, QString::number(access)});
        close(pair[1]);
        // Startup only. An idle, successfully rendered widget has no timer.
        startup_.setSingleShot(true);
        connect(&startup_, &QTimer::timeout, this, &WidgetProcess::fail);
        startup_.start(5000);
        return true;
    }

    bool resize(const QSize& size, double scale, const QByteArray& json, uint32_t sequence) {
        // Binding reevaluation and a new candidate can configure an existing
        // renderer again. Keep its page, credit and live state in that case.
        if (pixels_ != MAP_FAILED && setup_.width == size.width() &&
            setup_.height == size.height() && setup_.scale == scale && json_ == json)
            return true;
        if (json.size() > INT_MAX)
            return false;
        Message msg{Op::configure, sequence, size.width(), size.height(), scale, int(json.size())};
        const auto n = bytes(msg);
        if (!n)
            return false;
        const int fd = memfd_create("tvvt-widget", MFD_CLOEXEC | MFD_ALLOW_SEALING);
        if (fd < 0)
            return false;
        void* mem = MAP_FAILED;
        // A renderer can change every pixel. It cannot shrink the file under
        // the parent or change the parent's stride, dimensions or FD choice.
        if (!ftruncate(fd, n) && !fcntl(fd, F_ADD_SEALS, F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_SEAL))
            mem = mmap(nullptr, n, PROT_WRITE | PROT_READ, MAP_SHARED, fd, 0);
        if (mem != MAP_FAILED)
            memcpy(static_cast<char*>(mem) + n - json.size(), json.constData(), json.size());
        const bool ok = mem != MAP_FAILED && post(socket_, msg, fd);
        close(fd);
        if (!ok) {
            if (mem != MAP_FAILED)
                munmap(mem, n);
            return false;
        }
        if (pixels_ != MAP_FAILED)
            munmap(pixels_, size_);
        pixels_ = mem;
        size_ = n;
        setup_ = msg;
        json_ = json;
        owed_ = false;
        return true;
    }

    uint32_t serial() const {
        return setup_.serial;
    }

    void consumed(uint32_t sequence) {
        if (sequence != serial() || !owed_)
            return;
        owed_ = false;
        if (!post(socket_, {Op::consumed, sequence}))
            fail();
    }

    void pointer(Op op, const QPointF& at, int detail, int buttons) {
        if (!post(socket_, {op, serial(), qRound(at.x()), qRound(at.y()), 1, detail, buttons}))
            fail();
    }

private:
    WidgetView* view_;
    QProcess* child_ = nullptr;
    QSocketNotifier* read_ = nullptr;
    int socket_ = -1;
    QTimer startup_;
    void* pixels_ = MAP_FAILED;
    qsizetype size_ = 0;
    Message setup_{};
    QByteArray json_;
    bool owed_ = false;
    bool failed_ = false;

    void fail() {
        if (failed_)
            return;
        failed_ = true;
        read_->setEnabled(false);
        // Retire from the owner event, never from inside a notifier or
        // QProcess signal. Another reload may have retired us in the meantime.
        QMetaObject::invokeMethod(
            view_,
            [client = QPointer(this)] {
                if (client)
                    client->view_->failed(client);
            },
            Qt::QueuedConnection);
    }

    void receive() {
        Message packet{};
        const auto n = recv(socket_, &packet, sizeof(packet), MSG_DONTWAIT);
        if (n < 0 && (errno == EINTR || errno == EAGAIN))
            return;
        if (n == sizeof(packet) && packet.op == Op::invalid && packet.serial == serial()) {
            if (packet.width > 0)
                diagnostic = QStringLiteral("QML error at line %1, column %2")
                                 .arg(packet.width)
                                 .arg(qMax(1, packet.height));
            return fail();
        }
        if (n != sizeof(packet) || packet.op != Op::frame)
            return fail();
        if (packet.serial != serial())
            return; // superseded while a resize was being processed
        if (owed_ || pixels_ == MAP_FAILED)
            return fail();
        startup_.stop();
        owed_ = true;
        const QImage image(static_cast<const uchar*>(pixels_), setup_.width, setup_.height,
                           QImage::Format_ARGB32_Premultiplied);
        // Snapshot only on publication. QSG may render later, including
        // after hot reload, unmap, helper termination or an output resize.
        const auto snapshot = image.copy();
        if (snapshot.isNull())
            return fail();
        view_->frame(this, snapshot);
    }
};

WidgetView::WidgetView(QQuickItem* parent) : QQuickPaintedItem(parent) {
    setAcceptedMouseButtons(Qt::LeftButton | Qt::RightButton | Qt::MiddleButton);
    layout_.setSingleShot(true);
    connect(this, &WidgetView::sourceChanged, this, &WidgetView::retry);
    connect(this, &WidgetView::modelChanged, this, [this] { layout_.start(); });
    connect(&layout_, &QTimer::timeout, this, &WidgetView::configure);
}

WidgetView::~WidgetView() = default;

void WidgetView::retry() {
    restart_ = true;
    layout_.start();
}

void WidgetView::geometryChange(const QRectF& geometry, const QRectF& old) {
    QQuickPaintedItem::geometryChange(geometry, old);
    if (geometry.size() != old.size())
        layout_.start();
}

void WidgetView::itemChange(ItemChange change, const ItemChangeData& data) {
    QQuickPaintedItem::itemChange(change, data);
    if (change == ItemDevicePixelRatioHasChanged || change == ItemSceneChange)
        layout_.start();
}

void WidgetView::configure() {
    if (source_.isEmpty()) {
        candidate_.reset();
        active_.reset();
        frame_ = {};
        error_.clear();
        update();
        emit statusChanged();
        return;
    }
    if (!window() || width() <= 0 || height() <= 0)
        return;
    if (restart_) {
        restart_ = false;
        // Authority changes are a hard boundary. Never retain a more
        // privileged renderer if a replacement fails.
        if (currentAccess_ != access_) {
            active_.reset();
            frame_ = {};
            currentAccess_ = access_;
            update();
            emit statusChanged();
        }
        candidate_ = std::make_unique<WidgetProcess>(this);
        if (!candidate_->start(source_, access_)) {
            failed(candidate_.get());
            return;
        }
    }
    const auto scale = window()->effectiveDevicePixelRatio();
    const QSize size = (QSizeF(width(), height()) * scale).toSize();
    auto payload = QJsonObject::fromVariantMap(model_);
    if (!code_.isEmpty())
        payload.insert("_source", code_);
    const auto data = QJsonDocument(payload).toJson(QJsonDocument::Compact);
    for (auto* client : {active_.get(), candidate_.get()})
        if (client && !client->resize(size, scale, data, ++serial_))
            failed(client);
}

void WidgetView::failed(WidgetProcess* client) {
    const auto diagnostic = client->diagnostic;
    if (candidate_.get() == client)
        candidate_.reset();
    else if (active_.get() == client) {
        active_.reset();
        frame_ = {};
        update();
    }
    error_ = active_ ? "Reload failed" : diagnostic.isEmpty() ? "Widget unavailable" : diagnostic;
    emit statusChanged();
}

void WidgetView::frame(WidgetProcess* client, const QImage& image) {
    const bool changed = !ready() || candidate_.get() == client;
    if (candidate_.get() == client) {
        active_ = std::move(candidate_);
        error_.clear();
    }
    frameSerial_ = client->serial();
    frame_ = image;
    if (changed)
        emit statusChanged();
    update();
}

void WidgetView::paint(QPainter* painter) {
    if (frame_.isNull())
        return;
    painter->drawImage(boundingRect(), frame_);
    // Qt blocks the GUI thread for this sync. Send the credit on the GUI
    // thread and revalidate the generation after any queued source change.
    const auto generation = frameSerial_;
    QMetaObject::invokeMethod(
        this,
        [this, generation] {
            if (active_)
                active_->consumed(generation);
        },
        Qt::QueuedConnection);
}

void WidgetView::mousePressEvent(QMouseEvent* e) {
    if (active_)
        active_->pointer(Op::down, e->position(), e->button(), e->buttons().toInt());
}

void WidgetView::mouseMoveEvent(QMouseEvent* e) {
    if (active_)
        active_->pointer(Op::motion, e->position(), 0, e->buttons().toInt());
}

void WidgetView::mouseReleaseEvent(QMouseEvent* e) {
    if (active_)
        active_->pointer(Op::up, e->position(), e->button(), e->buttons().toInt());
}

void WidgetView::wheelEvent(QWheelEvent* e) {
    if (active_)
        active_->pointer(Op::scroll, e->position(), e->angleDelta().y(), e->buttons().toInt());
}
} // namespace tunix::shell
