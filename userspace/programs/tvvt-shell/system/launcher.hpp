// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once

#include <QAbstractListModel>
#include <QColor>
#include <QtQml/qqmlregistration.h>
#include <memory>

namespace tunix::shell {

/// One per panel engine, shared by all outputs. Only the visible opening
/// owns a query, window handles and a file watch. All calls are UI-thread only.
class LauncherModel : public QAbstractListModel {
    Q_OBJECT
    QML_ELEMENT
    Q_PROPERTY(bool busy READ busy NOTIFY stateChanged)
    Q_PROPERTY(QStringList disabled READ disabled NOTIFY stateChanged)
    Q_PROPERTY(QString message READ message NOTIFY stateChanged)
    Q_PROPERTY(QColor accent READ accent WRITE setAccent NOTIFY accentChanged)
    Q_PROPERTY(int count READ count NOTIFY stateChanged)

public:
    explicit LauncherModel(QObject* parent = nullptr);
    ~LauncherModel() override;

    int rowCount(const QModelIndex& parent = {}) const override;
    QVariant data(const QModelIndex& index, int role) const override;
    QHash<int, QByteArray> roleNames() const override;

    int count() const {
        return rowCount();
    }

    bool busy() const;
    QStringList disabled() const;
    QString message() const;
    QColor accent() const;
    void setAccent(QColor color);

    /// Open or retire a generation. A late worker can never publish after close.
    Q_INVOKABLE void begin(quint32 serial);
    /// Retire the view. Dispatch a staged choice only after the compositor
    /// acknowledges the still-focused opening on its private channel.
    Q_INVOKABLE void end(bool accepted);
    /// Replace session-local targets. Workspace IDs are opaque and windows weak.
    Q_INVOKABLE void setTargets(const QVariantList& windows, const QVariantList& workspaces);
    /// Latest text wins. No queued action is carried over to a different query.
    Q_INVOKABLE void filter(const QString& text);
    Q_INVOKABLE void refresh();
    Q_INVOKABLE void togglePin(int row);
    /// Stage the Launcher page in Appearance on the current activation ticket.
    Q_INVOKABLE void configure();
    /// Empty unless Tab should complete a path or switch provider.
    Q_INVOKABLE QString completion(int row) const;
    /// Act only on current rows. Destructive actions need a second confirmation.
    Q_INVOKABLE void choose(int row, bool alternate = false, bool confirmed = false);

signals:
    void stateChanged();
    void accentChanged();
    void ready();
    void dismiss();
    void activateWorkspace(const QString& id);
    void activateWindow(QObject* window);
    void sessionAction(const QString& name);
    void confirm(const QString& title);
    void notice(const QString& message);

private:
    enum Role {
        Title = Qt::UserRole,
        Markup,
        Subtitle,
        Icon,
        Provider,
        Secondary,
        Pinned,
        Pinnable
    };
    struct State;
    std::unique_ptr<State> state_;
};

} // namespace tunix::shell
