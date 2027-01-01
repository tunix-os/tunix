// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once

#include <QImage>
#include <QQuickPaintedItem>
#include <QTimer>
#include <memory>

namespace tunix::shell {

class WidgetProcess;

/// Offscreen widget presenter. Only a small, ordinary-user helper evaluates
/// third-party QML. A replacement takes over after its first successful frame.
class WidgetView : public QQuickPaintedItem {
    Q_OBJECT
    QML_ELEMENT
    Q_PROPERTY(QString source MEMBER source_ NOTIFY sourceChanged)
    Q_PROPERTY(quint64 revision MEMBER revision_ NOTIFY sourceChanged)
    Q_PROPERTY(QVariantMap model MEMBER model_ NOTIFY modelChanged)
    Q_PROPERTY(QString code MEMBER code_ NOTIFY sourceChanged)
    Q_PROPERTY(int access MEMBER access_ NOTIFY sourceChanged)
    Q_PROPERTY(QString error READ error NOTIFY statusChanged)
    Q_PROPERTY(bool ready READ ready NOTIFY statusChanged)

public:
    explicit WidgetView(QQuickItem* parent = nullptr);
    ~WidgetView() override;
    void paint(QPainter* painter) override;

    QString error() const {
        return error_;
    }

    bool ready() const {
        return !frame_.isNull();
    }

    Q_INVOKABLE void retry();

signals:
    void sourceChanged();
    void modelChanged();
    void statusChanged();

protected:
    void geometryChange(const QRectF& geometry, const QRectF& old) override;
    void itemChange(ItemChange change, const ItemChangeData& data) override;
    void mousePressEvent(QMouseEvent*) override;
    void mouseReleaseEvent(QMouseEvent*) override;
    void mouseMoveEvent(QMouseEvent*) override;
    void wheelEvent(QWheelEvent*) override;

private:
    friend class WidgetProcess;
    std::unique_ptr<WidgetProcess> active_, candidate_;
    QString source_, error_, code_;
    int access_ = 4, currentAccess_ = 4;
    quint64 revision_ = 0;
    QVariantMap model_;
    QImage frame_;
    QTimer layout_;
    uint32_t serial_ = 0, frameSerial_ = 0;
    bool restart_ = false;

    void configure();
    void failed(WidgetProcess* client);
    void frame(WidgetProcess* client, const QImage& image);
};

} // namespace tunix::shell
