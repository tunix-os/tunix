// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "desktop.hpp"
#include "media.hpp"
#include "appearance.h"
#include "shell.h"
#include "workspace.h"
#include "time_config.hpp"

#include <QtConcurrent/QtConcurrentRun>
#include <QtCore/QDateTime>
#include <QtCore/QPointer>
#include <QtCore/QRunnable>
#include <QtCore/QSet>
#include <QtCore/QTimer>
#include <QtDBus/QDBusConnection>
#include <QtGui/QGuiApplication>
#include <QtGui/QScreen>
#include <QtQuick/QQuickWindow>
#include <wayland-client.h>
#include <algorithm>
#include <cstring>
#include <ctime>

namespace tunix::shell {

QString Desktop::formatClock(int offset, const QString& format, const QDateTime& sample) const {
    return sample.toOffsetFromUtc(offset * 60).toString(format);
}

QVariantMap Desktop::clockText() const {
    // Reload libc's civil-time selection immediately after a zone change.
    // A Qt engine can otherwise retain the system zone it saw at startup.
    tzset();
    const auto now = time(nullptr);
    tm local{};
    if (!localtime_r(&now, &local))
        return {{"time", "--:--"}, {"day", ""}, {"date", ""}};
    const QDate day(1900 + local.tm_year, local.tm_mon + 1, local.tm_mday);
    const QTime clock(local.tm_hour, local.tm_min);
    tunix_time_settings settings{};
    const bool twelve = !time_config::read_preferences(settings) && settings.hours == 12;
    return {{"time", clock.toString(twelve ? "h:mm AP" : "HH:mm")},
            {"twelve", twelve},
            {"offset", int(local.tm_gmtoff / 60)},
            {"year", day.year()},
            {"month", day.month()},
            {"today", day.day()},
            {"day", day.toString("ddd, MMM d")},
            {"date", day.toString("ddd, d MMM yyyy")}};
}

using Manager = ext_workspace_manager_v1;
using Group = ext_workspace_group_handle_v1;
using Space = ext_workspace_handle_v1;
using Shell = tvvt_shell_v1;
constexpr auto CanActivateSpace = EXT_WORKSPACE_HANDLE_V1_WORKSPACE_CAPABILITIES_ACTIVATE;

// Qt owns reading, dispatch and flushing on this display. Use the default
// event queue on the GUI thread and never start a second dispatch loop or a
// round trip. A new public connection would not have the panel's globals.
struct Desktop::Connection {
    Desktop& model;
    wl_registry* registry = nullptr;
    Shell* shell = nullptr;
    Manager* manager = nullptr;
    tunix_appearance_v1* appearance = nullptr;
    uint32_t appearanceGlobal = 0;
    uint32_t managerGlobal = 0;
    uint32_t shellGlobal = 0;
    QList<QString> pending;
    QVariantList monitors;

    struct Membership {
        QSet<wl_output*> outputs;
        QSet<Space*> workspaces;
    };

    QHash<Group*, Membership> groups;
    QHash<Space*, Row> spaces;

    static Connection& self(void* cookie) {
        return *static_cast<Connection*>(cookie);
    }

    explicit Connection(Desktop& model) : model(model) {
        auto* api = qGuiApp->nativeInterface<QNativeInterface::QWaylandApplication>();
        if (!api || !api->display())
            return;
        registry = wl_display_get_registry(api->display());
        static constexpr wl_registry_listener listener = {
            [](void* data, wl_registry*, uint32_t id, const char* name, uint32_t version) {
                self(data).bind(id, name, version);
            },
            [](void* data, wl_registry*, uint32_t id) {
                auto& c = self(data);
                if (id == c.managerGlobal)
                    c.dropManager();
                if (id == c.shellGlobal)
                    c.dropShell();
                if (id == c.appearanceGlobal) {
                    tunix_appearance_v1_destroy(c.appearance);
                    c.appearance = nullptr;
                    c.appearanceGlobal = 0;
                }
            },
        };
        if (registry)
            wl_registry_add_listener(registry, &listener, this);
    }

    ~Connection() {
        if (registry)
            wl_registry_destroy(registry);
        if (shell)
            tvvt_shell_v1_destroy(shell);
        if (appearance)
            tunix_appearance_v1_destroy(appearance);
        releaseSpaces();
    }

    void bind(uint32_t id, const char* name, uint32_t version) {
        if (!version)
            return;
        if (!shell && !strcmp(name, tvvt_shell_v1_interface.name)) {
            shell = static_cast<Shell*>(
                wl_registry_bind(registry, id, &tvvt_shell_v1_interface, std::min(version, 5u)));
            if (!shell)
                return;
            shellGlobal = id;
            tvvt_shell_v1_add_listener(shell, &shellEvents, this);
            tvvt_shell_v1_enumerate(shell);
            if (version >= 5 && model.layoutDetail_)
                tvvt_shell_v1_observe_layout(shell, model.layoutDetail_);
            if (version >= 3 && model.offersLauncher_)
                tvvt_shell_v1_subscribe_launcher(shell, 1);
            if (version >= 2)
                model.media_ = std::make_unique<Media>(model);
            emit model.panelChanged();
        } else if (!manager && !strcmp(name, ext_workspace_manager_v1_interface.name)) {
            manager = static_cast<Manager*>(
                wl_registry_bind(registry, id, &ext_workspace_manager_v1_interface, 1));
            if (!manager)
                return;
            managerGlobal = id;
            ext_workspace_manager_v1_add_listener(manager, &managerEvents, this);
        } else if (!appearance && version >= 2 &&
                   !strcmp(name, tunix_appearance_v1_interface.name)) {
            appearance = static_cast<tunix_appearance_v1*>(
                wl_registry_bind(registry, id, &tunix_appearance_v1_interface, 2));
            if (appearance) {
                appearanceGlobal = id;
                tunix_appearance_v1_add_listener(appearance, &appearanceEvents, this);
            }
        }
    }

    void dropShell() {
        if (!shell)
            return;
        model.media_.reset();
        emit model.volumesChanged();
        tvvt_shell_v1_destroy(shell);
        shell = nullptr;
        shellGlobal = 0;
        if (model.launcherSerial_)
            emit model.launcherClosed(std::exchange(model.launcherSerial_, 0), false);
        monitors.clear();
        model.outputs_.clear();
        emit model.panelChanged();
        emit model.monitorsChanged();
        // Nothing is replayed on a replacement connection. A lost reply
        // cannot tell us whether the original request took effect.
        while (!pending.empty())
            emit model.actionFinished(pending.takeFirst(), EPIPE);
    }

    void releaseSpaces(bool finished = false) {
        for (auto* workspace : spaces.keys())
            ext_workspace_handle_v1_destroy(workspace);
        for (auto* group : groups.keys())
            ext_workspace_group_handle_v1_destroy(group);
        spaces.clear();
        groups.clear();
        if (manager) {
            if (!finished)
                ext_workspace_manager_v1_stop(manager);
            ext_workspace_manager_v1_destroy(manager);
        }
        manager = nullptr;
        managerGlobal = 0;
    }

    void dropManager(bool finished = false) {
        releaseSpaces(finished);
        model.publish({});
    }

    // Pair workspace groups with the wl_output instances actually bound by
    // Qt. A removed output must never be dereferenced through a saved pointer.
    void commit() {
        QHash<wl_output*, QString> names;
        for (auto* screen : QGuiApplication::screens()) {
            auto* native = screen->nativeInterface<QNativeInterface::QWaylandScreen>();
            if (native && native->output())
                names.insert(native->output(), screen->name());
        }
        for (auto& row : spaces)
            row.outputs.clear();
        for (const auto& group : std::as_const(groups)) {
            QStringList outputs;
            for (auto* output : group.outputs)
                if (names.contains(output))
                    outputs.append(names.value(output));
            std::sort(outputs.begin(), outputs.end());
            for (auto* space : group.workspaces) {
                auto it = spaces.find(space);
                if (it != spaces.end())
                    it->outputs = outputs;
            }
        }
        auto next = spaces.values();
        std::sort(next.begin(), next.end(), [](const Row& a, const Row& b) {
            return a.ordinal < b.ordinal || (a.ordinal == b.ordinal && a.id < b.id);
        });
        model.publish(std::move(next));
    }

    static constexpr tunix_appearance_v1_listener appearanceEvents = {
        [](void*, tunix_appearance_v1*) {},
        [](void*, tunix_appearance_v1*, const char*) {},
        [](void* data, tunix_appearance_v1*, uint32_t, uint32_t accent) {
            auto& model = self(data).model;
            if (model.accent_ != accent) {
                model.accent_ = accent;
                emit model.accentChanged();
            }
            emit model.appearanceReloaded();
        },
    };

    static constexpr tvvt_shell_v1_listener shellEvents = {
        [](void* data, Shell*, const char* id, const char* name, int x, int y, int w, int h,
           uint32_t millihertz, uint32_t terminal) {
            self(data).monitors.append(QVariantMap{{"id", id},
                                                   {"name", name},
                                                   {"x", x},
                                                   {"y", y},
                                                   {"width", w},
                                                   {"height", h},
                                                   {"millihertz", millihertz},
                                                   {"terminal", bool(terminal)}});
        },
        [](void* data, Shell*) {
            auto& c = self(data);
            if (c.model.outputs_ != c.monitors) {
                c.model.outputs_ = std::move(c.monitors);
                emit c.model.monitorsChanged();
            }
            c.monitors.clear();
        },
        [](void* data, Shell*, int error) {
            auto& c = self(data);
            if (!c.pending.empty())
                emit c.model.actionFinished(c.pending.takeFirst(), error);
        },
        [](void*, Shell* shell) { tvvt_shell_v1_enumerate(shell); },
        [](void* data, Shell*, uint32_t cookie, int error) {
            if (auto& media = self(data).model.media_)
                media->complete(cookie, error);
        },
        [](void* data, Shell*, uint32_t serial, const char* output) {
            auto& model = self(data).model;
            model.launcherSerial_ = serial;
            emit model.showLauncher(serial, QString::fromUtf8(output));
        },
        [](void* data, Shell*, uint32_t serial, uint32_t accepted) {
            auto& model = self(data).model;
            if (model.launcherSerial_ == serial) {
                model.launcherSerial_ = 0;
                emit model.launcherClosed(serial, accepted != 0);
            }
        },
        [](void* data, Shell*, const char* output, const char* tag, int x, int y, int w, int h,
           uint32_t covered) {
            emit self(data).model.layerPlacement(QString::fromUtf8(output), QString::fromUtf8(tag),
                                                 x, y, w, h, covered != 0);
        },
        [](void* data, Shell*, const char* output) {
            emit self(data).model.editLayout(QString::fromUtf8(output));
        },
    };

    static constexpr ext_workspace_group_handle_v1_listener groupEvents = {
        [](void*, Group*, uint32_t) {},
        [](void* data, Group* g, wl_output* o) { self(data).groups[g].outputs.insert(o); },
        [](void* data, Group* g, wl_output* o) { self(data).groups[g].outputs.remove(o); },
        [](void* data, Group* g, Space* s) { self(data).groups[g].workspaces.insert(s); },
        [](void* data, Group* g, Space* s) { self(data).groups[g].workspaces.remove(s); },
        [](void* data, Group* g) {
            self(data).groups.remove(g);
            ext_workspace_group_handle_v1_destroy(g);
        },
    };

    static constexpr ext_workspace_handle_v1_listener spaceEvents = {
        [](void* data, Space* s, const char* id) {
            self(data).spaces[s].id = QString::fromUtf8(id);
        },
        [](void* data, Space* s, const char* name) {
            self(data).spaces[s].name = QString::fromUtf8(name);
        },
        [](void* data, Space* s, wl_array* coords) {
            // TVVT arranges workspaces on one axis. An empty array is valid.
            self(data).spaces[s].ordinal =
                coords->size >= sizeof(uint32_t) ? *static_cast<const uint32_t*>(coords->data) : 0;
        },
        [](void* data, Space* s, uint32_t state) { self(data).spaces[s].state = state; },
        [](void* data, Space* s, uint32_t caps) { self(data).spaces[s].capabilities = caps; },
        [](void* data, Space* s) {
            auto& c = self(data);
            for (auto& group : c.groups)
                group.workspaces.remove(s);
            c.spaces.remove(s);
            ext_workspace_handle_v1_destroy(s);
        },
    };

    static constexpr ext_workspace_manager_v1_listener managerEvents = {
        [](void* data, Manager*, Group* group) {
            self(data).groups.insert(group, Membership{});
            ext_workspace_group_handle_v1_add_listener(group, &groupEvents, data);
        },
        [](void* data, Manager*, Space* s) {
            self(data).spaces.insert(s, Row{});
            ext_workspace_handle_v1_add_listener(s, &spaceEvents, data);
        },
        [](void* data, Manager*) { self(data).commit(); },
        [](void* data, Manager*) { self(data).dropManager(true); },
    };
};

Desktop::Desktop(QObject* parent) : QAbstractListModel(parent), connection_(new Connection(*this)) {
    if (qEnvironmentVariableIsEmpty("DBUS_SESSION_BUS_ADDRESS"))
        return;

    // Quickshell owns its exported objects on Qt's process-wide connection.
    // Let the compositor supervise a fresh panel after a broker replacement.
    // Restarting the panel leaves applications and the compositor untouched.
    auto session = QDBusConnection::sessionBus();
    if (session.isConnected())
        session.connect({}, "/org/freedesktop/DBus/Local", "org.freedesktop.DBus.Local",
                        "Disconnected", this, SLOT(sessionBusLost()));
    // Also cover a panel launched while the session bus is already down.
    if (!session.isConnected())
        sessionBusLost();
}

void Desktop::sessionBusLost() {
    if (sessionRetryMs_ || QDBusConnection::sessionBus().isConnected())
        return;
    retrySessionBus();
}

void Desktop::retrySessionBus() {
    // Qt caches the default bus even after a failed first connection. Probe
    // with a disposable connection instead. Leave the rest of the panel up
    // and keep authentication off its GUI thread during an extended outage.
    sessionRetryMs_ = sessionRetryMs_ ? std::min(30000, 2 * sessionRetryMs_) : 250;
    QTimer::singleShot(sessionRetryMs_, this, [this] {
        auto probe = QtConcurrent::run([] {
            const auto name = QStringLiteral("tvvt-session-probe");
            auto connection = QDBusConnection::connectToBus(QDBusConnection::SessionBus, name);
            const bool ready = connection.isConnected();
            QDBusConnection::disconnectFromBus(name);
            return ready;
        });
        probe.then(this, [this](bool ready) {
            if (ready)
                QCoreApplication::quit(); // The supervisor recreates all service objects together.
            else
                retrySessionBus();
        });
    });
}

Desktop::~Desktop() {
    media_.reset();
}

QVariantList Desktop::volumes() const {
    return media_ ? media_->volumes() : QVariantList{};
}

void Desktop::requestVolume(const QString& path, const QString& operation) {
    if (media_)
        media_->request(path, operation);
}

void Desktop::confirmMedia(quint32 cookie, quint64 id, const QString& operation,
                           quint64 attachment) {
    tvvt_shell_v1_media(connection_->shell, cookie, QByteArray::number(id).constData(),
                        operation.toUtf8().constData(), QByteArray::number(attachment).constData());
}

void Desktop::cancelMedia(quint32 cookie) {
    tvvt_shell_v1_cancel_media(connection_->shell, cookie);
}

bool Desktop::panel() const {
    return connection_->shell;
}

bool Desktop::action(const QString& name, const QString& argument) {
    if (!panel() || name.isEmpty() || name.contains(QChar::Null) || argument.contains(QChar::Null))
        return false;
    connection_->pending.append(name);
    tvvt_shell_v1_action(connection_->shell, name.toUtf8(), argument.toUtf8());
    return true;
}

void Desktop::observeLayout(int detail) {
    if (detail < 0 || detail > 2 || detail == layoutDetail_)
        return;
    layoutDetail_ = detail;
    if (panel() && tvvt_shell_v1_get_version(connection_->shell) >= 5)
        tvvt_shell_v1_observe_layout(connection_->shell, detail);
}

void Desktop::offerLauncher(bool enabled) {
    offersLauncher_ = enabled;
    if (panel() && tvvt_shell_v1_get_version(connection_->shell) >= 3)
        tvvt_shell_v1_subscribe_launcher(connection_->shell, enabled);
}

bool Desktop::resumeLauncher(quint32 serial, quint32 layer, QObject* target) {
    auto* window = qobject_cast<QQuickWindow*>(target);
    if (!serial || serial != launcherSerial_ || !layer || !window || !window->isVisible() ||
        !panel() || tvvt_shell_v1_get_version(connection_->shell) < 4)
        return false;

    // An older swap can still be in flight. First synchronize the new
    // contents, then wait until that frame has been submitted. Only the
    // GUI thread may touch the shell connection or the opening serial.
    auto reveal = [self = QPointer(this), serial, layer]() {
        QMetaObject::invokeMethod(
            qApp,
            [self, serial, layer] {
                if (self && self->launcherSerial_ == serial && self->panel())
                    tvvt_shell_v1_resume_launcher(self->connection_->shell, serial, layer);
            },
            Qt::QueuedConnection);
    };
    window->scheduleRenderJob(QRunnable::create([window, reveal] {
                                  window->scheduleRenderJob(QRunnable::create(reveal),
                                                            QQuickWindow::AfterSwapStage);
                              }),
                              QQuickWindow::AfterSynchronizingStage);
    window->update();
    return true;
}

void Desktop::finishLauncher(quint32 serial, bool activate) {
    if (!serial || serial != launcherSerial_ || !panel())
        return;
    tvvt_shell_v1_finish_launcher(connection_->shell, serial, activate);
}

QVariantList Desktop::workspaceTargets(const QString& output) const {
    QVariantList result;
    for (const Row& row : rows_)
        if ((row.capabilities & CanActivateSpace) && row.outputs.contains(output))
            result.append(
                QVariantMap{{"id", row.id}, {"name", row.name}, {"ordinal", row.ordinal}});
    return result;
}

bool Desktop::activate(const QString& id) {
    if (id.isEmpty() || !connection_->manager)
        return false;
    const auto& spaces = connection_->spaces;
    for (auto it = spaces.begin(); it != spaces.end(); ++it) {
        if (it->id == id && (it->capabilities & CanActivateSpace)) {
            ext_workspace_handle_v1_activate(it.key());
            ext_workspace_manager_v1_commit(connection_->manager);
            return true;
        }
    }
    return false;
}

// Wayland updates take effect as a batch at done. A focus change leaves all
// delegates alive. Reset only when the ordered list of workspace IDs changes.
void Desktop::publish(QList<Row> next) {
    bool resized = next.size() != rows_.size();
    if (resized || !std::equal(rows_.begin(), rows_.end(), next.begin(),
                               [](const Row& a, const Row& b) { return a.id == b.id; })) {
        beginResetModel();
        rows_ = std::move(next);
        endResetModel();
        if (resized)
            emit countChanged();
        return;
    }

    // A binding can read any row synchronously in response to dataChanged.
    // Publish both sides of a focus change before notifying the first observer.
    int first = 0, last = count() - 1;
    while (first <= last && rows_[first] == next[first])
        ++first;
    if (first > last)
        return;
    while (rows_[last] == next[last])
        --last;
    rows_.swap(next);
    emit dataChanged(index(first), index(last));
}

int Desktop::rowCount(const QModelIndex& parent) const {
    return parent.isValid() ? 0 : count();
}

QVariant Desktop::data(const QModelIndex& i, int role) const {
    if (!i.isValid() || i.row() >= count())
        return {};
    const auto& row = rows_[i.row()];
    switch (role) {
    case Id:
        return row.id;
    case Name:
        return row.name;
    case Ordinal:
        return row.ordinal;
    case Active:
        return bool(row.state & EXT_WORKSPACE_HANDLE_V1_STATE_ACTIVE);
    case Urgent:
        return bool(row.state & EXT_WORKSPACE_HANDLE_V1_STATE_URGENT);
    case Hidden:
        return bool(row.state & EXT_WORKSPACE_HANDLE_V1_STATE_HIDDEN);
    case CanActivate:
        return bool(row.capabilities & CanActivateSpace);
    case Outputs:
        return row.outputs;
    default:
        return {};
    }
}

QHash<int, QByteArray> Desktop::roleNames() const {
    return {{Id, "workspaceId"},          {Name, "workspaceName"}, {Ordinal, "ordinal"},
            {Active, "selected"},         {Urgent, "urgent"},      {Hidden, "hidden"},
            {CanActivate, "canActivate"}, {Outputs, "outputNames"}};
}

OutputWorkspaces::OutputWorkspaces(QObject* parent) : QSortFilterProxyModel(parent) {
    connect(this, &QAbstractItemModel::modelReset, this, &OutputWorkspaces::selectionChanged);
    connect(this, &QAbstractItemModel::rowsInserted, this, &OutputWorkspaces::selectionChanged);
    connect(this, &QAbstractItemModel::rowsRemoved, this, &OutputWorkspaces::selectionChanged);
    connect(this, &QAbstractItemModel::dataChanged, this, &OutputWorkspaces::selectionChanged);
}

void OutputWorkspaces::setOutputName(const QString& name) {
    if (name == output_)
        return;
    beginFilterChange();
    output_ = name;
    endFilterChange(Direction::Rows);
    emit outputNameChanged();
}

bool OutputWorkspaces::filterAcceptsRow(int row, const QModelIndex& parent) const {
    if (output_.isEmpty() || parent.isValid())
        return false;
    const auto i = sourceModel()->index(row, 0);
    return !i.data(Desktop::Hidden).toBool() &&
           i.data(Desktop::Outputs).toStringList().contains(output_);
}

int OutputWorkspaces::selection() const {
    for (int row = 0; row < rowCount(); ++row)
        if (index(row, 0).data(Desktop::Active).toBool())
            return row;
    return -1;
}

bool OutputWorkspaces::step(int direction) {
    auto* desktop = qobject_cast<Desktop*>(sourceModel());
    const int current = selection();
    if (!desktop || current < 0 || !direction)
        return false;
    const int last = rowCount() - 1;
    const int next =
        direction > 0 ? (current == last ? 0 : current + 1) : (current ? current - 1 : last);
    return desktop->activate(index(next, 0).data(Desktop::Id).toString());
}

} // namespace tunix::shell
