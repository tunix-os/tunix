// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once

#include <QFileSystemWatcher>
#include <QSet>
#include <QTimer>
#include <QVariantList>
#include <QtQml/qqmlregistration.h>

namespace tunix::shell {

/// Discover installed widget entry points and watch their source files.
class WidgetCatalog : public QObject {
    Q_OBJECT
    QML_ELEMENT
    QML_SINGLETON
    Q_PROPERTY(QVariantList entries READ entries NOTIFY changed)

public:
    explicit WidgetCatalog(QObject* parent = nullptr);

    QVariantList entries() const {
        return entries_;
    }

    /// Return typed option values. Unknown keys stay in the layout only.
    Q_INVOKABLE QVariantMap resolve(const QVariantList& options, const QVariantMap& saved) const;

    /// Obtain the editable QML for a package, panel control or desktop card.
    Q_INVOKABLE QString sourceText(const QString& type, bool desktop = false) const;
    /// A supervised recovery launch suppresses custom code until the next login.
    Q_PROPERTY(bool recovery READ recovery CONSTANT)

    bool recovery() const {
        return qEnvironmentVariableIsSet("TVVT_PANEL_RECOVERY");
    }

signals:
    void changed();

private:
    QFileSystemWatcher watch_;
    QTimer debounce_;
    QVariantList entries_;
    QSet<QString> modified_;
    quint64 serial_ = 0;
    void scan();
};

} // namespace tunix::shell
