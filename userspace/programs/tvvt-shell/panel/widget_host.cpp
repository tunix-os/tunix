// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "widget_channel.hpp"

#include <QGuiApplication>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMouseEvent>
#include <QQmlComponent>
#include <QQmlContext>
#include <QQmlEngine>
#include <QQuickItem>
#include <QQuickRenderControl>
#include <QQuickRenderTarget>
#include <QQuickWindow>
#include <QSocketNotifier>
#include <QTimer>
#include <cmath>
#include <tunix/confinement.h>
#include <sys/mman.h>
#include <sys/stat.h>

namespace tunix::widget {
namespace {

/// QML supplied by the account runs as an ordinary application with an
/// offscreen window. No private compositor, launcher or seat handle crosses
/// exec. Qt Quick's software scene graph draws directly into the shared page.
class Host : public QObject {
    QSocketNotifier input_{channel, QSocketNotifier::Read};
    QQmlEngine engine_;
    QQuickRenderControl control_;
    QQuickWindow window_{&control_};
    std::unique_ptr<QQuickItem> root_;
    QUrl source_;
    QTimer draw_;
    QImage image_;
    void* memory_ = MAP_FAILED;
    qsizetype size_ = 0;
    uint32_t serial_ = 0;
    bool pending_ = false, dirty_ = false;

    // Send only coordinates across the trust boundary. Keep the socket
    // alive until the owner receives the failure and retires this helper.
    bool checking_ = false, rejected_ = false;

    void reject(const QList<QQmlError>& errors) {
        if (!checking_ || rejected_ || errors.isEmpty())
            return;
        rejected_ = true;
        const auto& error = errors.front();
        if (!post(channel, {Op::invalid, serial_, error.line(), error.column()}))
            QCoreApplication::exit(1);
    }

    void invalidate() {
        dirty_ = true;
        if (root_ && !pending_ && !draw_.isActive())
            draw_.start();
    }

    void render() {
        if (!dirty_ || pending_ || !root_)
            return;
        pending_ = true;
        dirty_ = false;
        control_.polishItems();
        control_.sync();
        control_.render();
        if (rejected_)
            return;
        checking_ = false;
        // The parent returns this generation's credit after presenting. A
        // hidden or occluded surface never accumulates a backlog of frames.
        if (!post(channel, {Op::frame, serial_}))
            QCoreApplication::exit(1);
    }

    void detach() {
        window_.setRenderTarget({});
        image_ = {};
        if (memory_ != MAP_FAILED)
            munmap(memory_, size_);
        memory_ = MAP_FAILED;
    }

    bool configure(const Message& m, int fd) {
        struct stat info{};
        const auto n = bytes(m);
        if (!n || fstat(fd, &info) || info.st_size != n || !std::isfinite(m.scale) || m.scale <= 0)
            return false;
        auto* base = mmap(nullptr, n, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (base == MAP_FAILED)
            return false;
        detach();
        memory_ = base;
        size_ = n;
        serial_ = m.serial;
        pending_ = false;
        const char* data = static_cast<const char*>(base) + size_ - m.detail;
        auto model = QJsonDocument::fromJson(QByteArray::fromRawData(data, m.detail))
                         .object()
                         .toVariantMap();
        const auto code = model.take("_source").toString();
        if (!root_)
            checking_ = !code.isEmpty();
        engine_.rootContext()->setContextProperty("tvvt", model);

        image_ = QImage(static_cast<uchar*>(base), m.width, m.height,
                        QImage::Format_ARGB32_Premultiplied);
        if (image_.isNull())
            return false;
        image_.setDevicePixelRatio(m.scale);
        auto target = QQuickRenderTarget::fromPaintDevice(&image_);
        target.setDevicePixelRatio(m.scale);
        window_.setRenderTarget(target);
        const auto logical = image_.deviceIndependentSize().toSize();
        window_.resize(logical);
        window_.contentItem()->setSize(logical);
        if (!root_) {
            QQmlComponent component(&engine_);
            if (code.isEmpty())
                component.loadUrl(source_);
            else
                component.setData(code.toUtf8(), source_);
            if (!component.isReady()) {
                reject(component.errors());
                return false;
            }
            std::unique_ptr<QObject> object(component.create());
            auto* item = qobject_cast<QQuickItem*>(object.get());
            if (!item)
                return false;
            root_.reset(item);
            object.release();
            root_->setParentItem(window_.contentItem());
        }
        root_->setSize(logical);
        invalidate();
        return true;
    }

    void input() {
        Message m{};
        iovec vec{&m, sizeof(m)};
        alignas(cmsghdr) unsigned char control[CMSG_SPACE(sizeof(int))]{};
        msghdr packet{};
        packet.msg_iov = &vec;
        packet.msg_iovlen = 1;
        packet.msg_control = control;
        packet.msg_controllen = sizeof(control);
        const auto received = recvmsg(channel, &packet, MSG_CMSG_CLOEXEC | MSG_DONTWAIT);
        if (received < 0 && (errno == EAGAIN || errno == EINTR))
            return;
        if (received != sizeof(m) || (packet.msg_flags & (MSG_TRUNC | MSG_CTRUNC)))
            return QCoreApplication::exit(1);
        if (m.op == Op::configure) {
            const auto* c = CMSG_FIRSTHDR(&packet);
            if (!c || c->cmsg_level != SOL_SOCKET || c->cmsg_type != SCM_RIGHTS ||
                c->cmsg_len != CMSG_LEN(sizeof(int)))
                return QCoreApplication::exit(1);
            int fd;
            memcpy(&fd, CMSG_DATA(c), sizeof(fd));
            const bool ok = configure(m, fd);
            close(fd);
            if (!ok && !rejected_) {
                qWarning() << "Cannot configure widget" << errno;
                QCoreApplication::exit(2);
            }
            return;
        }
        if (m.serial != serial_ || !root_)
            return;
        if (m.op == Op::consumed) {
            pending_ = false;
            if (dirty_)
                invalidate();
            return;
        }
        const QPointF p(m.width, m.height);
        const auto buttons = Qt::MouseButtons(m.buttons);
        if (m.op == Op::scroll) {
            QWheelEvent ev(p, p, {}, {0, m.detail}, buttons, Qt::NoModifier, Qt::NoScrollPhase,
                           false);
            QCoreApplication::sendEvent(&window_, &ev);
        } else {
            const auto type = m.op == Op::down ? QEvent::MouseButtonPress
                              : m.op == Op::up ? QEvent::MouseButtonRelease
                                               : QEvent::MouseMove;
            QMouseEvent ev(type, p, p, static_cast<Qt::MouseButton>(m.detail), buttons,
                           Qt::NoModifier);
            QCoreApplication::sendEvent(&window_, &ev);
        }
    }

public:
    explicit Host(const QString& path) : source_(QUrl::fromLocalFile(path)) {
        window_.setColor(Qt::transparent);
        draw_.setSingleShot(true);
        connect(&input_, &QSocketNotifier::activated, this, &Host::input);
        connect(&draw_, &QTimer::timeout, this, &Host::render);
        connect(&control_, &QQuickRenderControl::sceneChanged, this, &Host::invalidate);
        connect(&control_, &QQuickRenderControl::renderRequested, this, &Host::invalidate);
        connect(&engine_, &QQmlEngine::warnings, this, &Host::reject);
        connect(&engine_, &QQmlEngine::quit, qApp, &QCoreApplication::quit);
    }

    ~Host() override {
        root_.reset();
        control_.invalidate();
        detach();
    }
};
} // namespace
} // namespace tunix::widget

int main(int argc, char** argv) {
    if (argc != 3 || !argv[2][0] || argv[2][1] || argv[2][0] < '0' || argv[2][0] > '4')
        return 2;
    // Apply a fresh, irreversible process ceiling before Qt creates any
    // threads or evaluates code. 4 retains the existing ordinary app model.
    const int access = argv[2][0] - '0';
    if (access != 4) {
        // Qt dynamically loads its platform and import plugins. EXEC
        // permits image replacement under the same ceiling, not children.
        uint64_t mask = TU_ALLOW_PATHS | TU_ALLOW_EXEC | TU_ALLOW_RECEIVE_FDS;
        if (access & 1)
            mask |= TU_ALLOW_NETWORK | TU_ALLOW_RESOLVE;
        if (access & 2)
            mask |= TU_ALLOW_MUTATE_PATHS;
        if (tunix_confine(mask) != 0) {
            perror("Cannot set widget permissions");
            return 3;
        }
    }
    const QString source = QString::fromLocal8Bit(argv[1]);
    qputenv("QT_QPA_PLATFORM", "offscreen");
    QQuickWindow::setGraphicsApi(QSGRendererInterface::Software);
    QGuiApplication app(argc, argv);
    tunix::widget::Host host(source);
    return app.exec();
}
