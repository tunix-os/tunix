// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once

#include <QPointer>
#include <QQuickItem>

namespace tunix::shell {

/// Live Qt Quick content in the panel's engine, with one context per instance.
class ShellContent : public QQuickItem {
    Q_OBJECT
    QML_ELEMENT

public:
    using QQuickItem::QQuickItem;

    /// On the GUI thread, load a trusted widget from source (or file if empty).
    /// On failure return a diagnostic and keep the current item and its state.
    Q_INVOKABLE QString replace(const QString& source, const QString& file, QObject* model);

protected:
    void geometryChange(const QRectF& next, const QRectF& previous) override;

private:
    QPointer<QQuickItem> current_;
};

} // namespace tunix::shell
