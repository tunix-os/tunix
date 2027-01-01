// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once

#include <QtCore/QAbstractListModel>
#include <QtCore/QDateTime>
#include <QtCore/QSortFilterProxyModel>
#include <QtGui/QColor>
#include <QtQml/qqmlregistration.h>
#include <tunix/appearance_style.h>
#include <memory>
#include "theme.hpp"

namespace tunix::shell {

class Media;

/**
 * Session control and compositor-published workspaces on Qt's own connection.
 *
 * In QML use Desktop as a list model and activate by workspaceId. Names,
 * coordinates and output membership can change. Public application connections
 * expose no private controls, even for an application launched by the panel.
 */
class Desktop : public QAbstractListModel {
    Q_OBJECT
    QML_ELEMENT
    QML_SINGLETON
    Q_PROPERTY(bool panel READ panel NOTIFY panelChanged)
    Q_PROPERTY(QVariantList monitors READ monitors NOTIFY monitorsChanged)
    Q_PROPERTY(QVariantList volumes READ volumes NOTIFY volumesChanged)
    Q_PROPERTY(int count READ count NOTIFY countChanged)
    Q_PROPERTY(QColor accent READ accent NOTIFY accentChanged)
    Q_PROPERTY(QColor accentInk READ accentInk NOTIFY accentChanged)

public:
    explicit Desktop(QObject* parent = nullptr);
    ~Desktop() override;

    /// True only while the compositor has offered its private shell protocol.
    bool panel() const;

    /// Live account accent and a readable text color for solid accent fills.
    QColor accent() const {
        return QColor::fromRgb(accent_);
    }

    QColor accentInk() const {
        return QColor::fromRgb(appearance_accent_ink(accent_));
    }

    /// Completed slot snapshot. Geometry is logical, refresh is millihertz.
    QVariantList monitors() const {
        return outputs_;
    }

    /// Number of published workspaces, including those on disconnected outputs.
    int count() const {
        return static_cast<int>(rows_.size());
    }

    int rowCount(const QModelIndex& parent = {}) const override;
    QVariant data(const QModelIndex& index, int role) const override;
    QHash<int, QByteArray> roleNames() const override;

    /// Removable filesystems from the system bus. The object path is valid
    /// only for the current attachment. No raw storage handle crosses Qt.
    QVariantList volumes() const;

    /// Request an interactive operation on a published path. Completion or
    /// refusal is reported through mediaMessage. Never retry automatically.
    Q_INVOKABLE void requestVolume(const QString& path, const QString& operation);

    /// Send a named compositor action. True means queued. Await actionFinished.
    Q_INVOKABLE bool action(const QString& name, const QString& argument = {});

    /// Observe final layer placements (1), including overlap (2), or unsubscribe (0).
    Q_INVOKABLE void observeLayout(int detail);

    /// Advertise the UI only when it can respond to a new opening.
    Q_INVOKABLE void offerLauncher(bool enabled);
    /// Queue a reveal after a new Qt Quick frame, or return false to remap instead.
    Q_INVOKABLE bool resumeLauncher(quint32 serial, quint32 layer, QObject* window);
    /// Relinquish the current serial. Old events never target a new opening.
    Q_INVOKABLE void finishLauncher(quint32 serial, bool activate);
    /// Current workspaces on the given output. Activation revalidates the ID.
    Q_INVOKABLE QVariantList workspaceTargets(const QString& output) const;

    /// Request activation only for a live handle advertising that capability.
    Q_INVOKABLE bool activate(const QString& workspaceId);

    /// Resolve a shell layout to its Qt palette without polling account files.
    Q_INVOKABLE QVariantMap themeColors(const QString& name) const {
        return shellColors(name);
    }

    /// Sample the local day, date and time once for all outputs on a minute
    /// tick or after Settings publishes a change. No authority is required.
    Q_INVOKABLE QVariantMap clockText() const;
    /// Format one shared clock sample in a fixed UTC offset measured in minutes.
    Q_INVOKABLE QString formatClock(int offset, const QString& format,
                                    const QDateTime& sample) const;

signals:
    /// The compositor requests a toggle on this output or cancellation on lock.
    void editLayout(const QString& output);
    /// Logical coordinates relative to the live output. Tags are presentation IDs only.
    void layerPlacement(const QString& output, const QString& tag, int x, int y, int width,
                        int height, bool covered);
    void showLauncher(quint32 serial, const QString& output);
    void launcherClosed(quint32 serial, bool accepted);
    void appearanceReloaded();
    void panelChanged();
    void volumesChanged();
    void mediaMessage(const QString& message);
    void monitorsChanged();
    void countChanged();
    void accentChanged();

    /// One ordered result per submitted action. Zero means success.
    void actionFinished(const QString& name, int error);

private slots:
    void sessionBusLost();

private:
    friend class OutputWorkspaces;
    friend class Media;
    int sessionRetryMs_ = 0; ///< Zero while healthy. Only one broker probe can be pending.
    void retrySessionBus();

    std::unique_ptr<Media> media_;
    void confirmMedia(quint32 cookie, quint64 id, const QString& operation, quint64 attachment);
    void cancelMedia(quint32 cookie);

    enum Role { Id = Qt::UserRole, Name, Ordinal, Active, Urgent, Hidden, CanActivate, Outputs };

    struct Row {
        QString id;
        QString name;
        QStringList outputs;
        quint32 ordinal = 0;
        quint32 state = 0;
        quint32 capabilities = 0;
        bool operator==(const Row&) const = default;
    };

    int layoutDetail_ = 0;
    bool offersLauncher_ = false;
    quint32 launcherSerial_ = 0;
    struct Connection;
    QList<Row> rows_;
    QVariantList outputs_;
    uint32_t accent_ = TU_APPEARANCE_ACCENT;
    std::unique_ptr<Connection> connection_;

    void publish(QList<Row> next);
};

/**
 * Virtualized view of Desktop for one named Wayland output. Bind sourceModel
 * to Desktop. A selection follows its handle through moves and renumbering.
 */
class OutputWorkspaces : public QSortFilterProxyModel {
    Q_OBJECT
    QML_ELEMENT
    Q_PROPERTY(QString outputName READ outputName WRITE setOutputName NOTIFY outputNameChanged)
    Q_PROPERTY(int selection READ selection NOTIFY selectionChanged)

public:
    explicit OutputWorkspaces(QObject* parent = nullptr);

    QString outputName() const {
        return output_;
    }

    void setOutputName(const QString& name);

    /// Zero-based visible row, or -1 between monitor and workspace batches.
    int selection() const;
    /// Request the adjacent workspace, wrapping within this output only.
    Q_INVOKABLE bool step(int direction);

signals:
    void outputNameChanged();
    void selectionChanged();

private:
    bool filterAcceptsRow(int row, const QModelIndex& parent) const override;
    QString output_;
};

} // namespace tunix::shell
