// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once

#include <QFileSystemWatcher>
#include <QJsonObject>
#include <QTimer>
#include <QUrl>
#include <QtQml/qqmlregistration.h>

namespace tunix::shell {

/// Validate a complete v1 layout before any live surfaces are touched.
/// Unknown widget types remain in the document so a package can return.
QString layoutError(const QJsonObject& document);

/**
 * Single GUI-thread owner of a login's desktop layout. Previews are memory
 * only. External changes are never overwritten by a stale editing session.
 * Cancel returns to the most recent valid external version.
 */
class LayoutStore : public QObject {
    Q_OBJECT
    QML_ELEMENT
    QML_SINGLETON
    Q_PROPERTY(QJsonObject document READ document NOTIFY changed)
    Q_PROPERTY(bool editing READ editing NOTIFY stateChanged)
    Q_PROPERTY(bool dirty READ dirty NOTIFY stateChanged)
    Q_PROPERTY(bool conflict READ conflict NOTIFY stateChanged)
    Q_PROPERTY(bool followsTheme READ followsTheme NOTIFY stateChanged)
    Q_PROPERTY(bool canUndo READ canUndo NOTIFY stateChanged)
    Q_PROPERTY(bool canRedo READ canRedo NOTIFY stateChanged)
    Q_PROPERTY(QString error READ error NOTIFY stateChanged)
    Q_PROPERTY(QStringList saved READ saved NOTIFY stateChanged)

public:
    explicit LayoutStore(QObject* parent = nullptr);

    QJsonObject document() const {
        return current_;
    }

    bool editing() const {
        return cursor_ >= 0;
    }

    bool dirty() const {
        return editing() && (followsTheme() != following_ || current_ != committed_);
    }

    bool followsTheme() const {
        return editing() ? history_[cursor_].automatic : following_;
    }

    bool conflict() const {
        return conflict_;
    }

    bool canUndo() const {
        return cursor_ > 0;
    }

    bool canRedo() const {
        return editing() && cursor_ + 1 < history_.size();
    }

    QString error() const {
        return error_;
    }

    QStringList saved() const {
        return saved_;
    }

    /// Honor the legacy style's geometry until the first custom layout is saved.
    Q_INVOKABLE void followStyle(const QString& name);
    Q_INVOKABLE void begin();
    /// A named gesture combines consecutive slider previews into one undo step.
    Q_INVOKABLE bool preview(const QJsonObject& next, const QString& gesture = {});
    Q_INVOKABLE void undo();
    Q_INVOKABLE void redo();
    Q_INVOKABLE void cancel();
    /// Publish atomically. On an I/O error keep the draft and the previous file.
    Q_INVOKABLE bool apply();
    Q_INVOKABLE bool preset(const QString& name);
    /// Preview following the selected theme. Only Apply removes the override.
    Q_INVOKABLE bool useTheme();
    Q_INVOKABLE bool saveAs(const QString& name);
    Q_INVOKABLE bool load(const QString& name);
    Q_INVOKABLE bool restore();
    /// Import into the preview only. Export creates a new JSON file exclusively.
    Q_INVOKABLE bool importFile(const QString& filename);
    Q_INVOKABLE bool exportFile(const QString& filename);
    /// Stable across reordering and independent of widget type.
    Q_INVOKABLE QString newId() const;
    /// Only local file paths can become wallpaper sources. Escape URL metacharacters.
    Q_INVOKABLE QUrl localImage(const QString& path) const;

signals:
    void changed();
    void stateChanged();
    void warning(const QString& reason);

private:
    QString directory_, style_, error_, gesture_;
    QFileSystemWatcher watcher_;
    QTimer settle_;
    QStringList saved_;
    QJsonObject current_, committed_;

    struct Revision {
        QJsonObject layout;
        bool automatic;
    };

    QList<Revision> history_;
    qsizetype cursor_ = -1;
    QByteArray disk_;
    bool present_ = false;
    bool conflict_ = false;
    bool following_ = true;
    bool record(const QJsonObject& next, const QString& gesture, bool automatic);
    void watch();
    void refresh();
    void update(const QJsonObject& next);
    void scan();
    bool fail(const QString& reason);
    QString path() const;
    QJsonObject stock(const QString& name) const;
};
} // namespace tunix::shell
