// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "launcher.hpp"
#include "process.hpp"
#include "match.hpp"
#include "results.hpp"
#include "scanner.hpp"

#include <QtConcurrent/QtConcurrentRun>
#include <QClipboard>
#include <QDateTime>
#include <QDBusConnection>
#include <QDBusMessage>
#include <QDBusPendingCallWatcher>
#include <QDBusPendingReply>
#include <QDir>
#include <ctime>
#include <QGuiApplication>
#include <QMimeDatabase>
#include <QPointer>
#include <QProcess>
#include <QUrl>
#include <unistd.h>
#include <functional>

namespace tunix::shell {
using namespace tunix::search;

namespace {

QString provider(Kind kind) {
    switch (kind) {
    case Kind::App:
        return "Application";
    case Kind::Window:
        return "Window";
    case Kind::Command:
        return "Command";
    case Kind::Calculator:
        return "Calculator";
    case Kind::Setting:
        return "Settings";
    case Kind::Folder:
        return "Folder";
    case Kind::File:
        return "File";
    case Kind::Workspace:
        return "Workspace";
    case Kind::Power:
        return "Session";
    }
    return {};
}

QString secondary(Kind kind) {
    switch (kind) {
    case Kind::App:
        return "New instance";
    case Kind::Folder:
    case Kind::File:
        return "Show in folder";
    case Kind::Command:
        return "Without terminal";
    default:
        return {};
    }
}

QString filePath(const Entry& entry) {
    return entry.target.startsWith('/') ? entry.target : entry.subtitle + entry.target;
}

void reveal(LauncherModel& model, const QString& path) {
    // A filesystem root has no enclosing directory to reveal it in.
    const auto method = QDir::cleanPath(path) == "/" ? "ShowFolders" : "ShowItems";
    auto call = QDBusMessage::createMethodCall("org.freedesktop.FileManager1",
                                               "/org/freedesktop/FileManager1",
                                               "org.freedesktop.FileManager1", method);
    call << QStringList{QUrl::fromLocalFile(path).toString(QUrl::FullyEncoded)} << QString();
    auto* watcher =
        new QDBusPendingCallWatcher(QDBusConnection::sessionBus().asyncCall(call), &model);
    QObject::connect(watcher, &QDBusPendingCallWatcher::finished, &model, [watcher, &model] {
        QDBusPendingReply<> reply = *watcher;
        watcher->deleteLater();
        if (reply.isError())
            emit model.notice("Could not show this item in Files");
    });
}

// The panel connects over a private socketpair. Every new client must use
// WAYLAND_DISPLAY and acquire a fresh ordinary connection.
bool start(LauncherModel& model, const QString& program, const QStringList& args,
           bool helper = false, std::function<void()> success = {}) {
    auto* child = new QProcess(&model);
    prepareChild(*child);
    child->setProgram(program);
    child->setArguments(args);
    child->setStandardInputFile(QProcess::nullDevice());
    child->setProcessChannelMode(QProcess::ForwardedChannels);
    if (!helper) {
        bool started = child->startDetached();
        child->deleteLater();
        return started;
    }

    // Observe one-shot helpers asynchronously. A failed or uncertain request
    // must never be launched a second time as a fallback.
    QObject::connect(child, &QProcess::errorOccurred, &model, [child, &model](auto error) {
        if (error == QProcess::FailedToStart) {
            emit model.notice("Could not start " + child->program());
            child->deleteLater();
        }
    });
    QObject::connect(
        child, &QProcess::finished, &model, [child, &model, success](int code, auto status) {
            if (status != QProcess::NormalExit || code)
                emit model.notice("Request failed · " + child->program().section('/', -1));
            else if (success)
                success();
            child->deleteLater();
        });
    child->start();
    return true;
}
} // namespace

struct LauncherModel::State {
    LauncherModel& model;
    Scanner apps, files;
    Preferences prefs;
    QString query;
    QColor accent;
    QList<QPointer<QObject>> handles;
    QList<Entry> windows, workspaces;
    Results results;
    bool open = false, pending = false, dirty = false;
    const bool trace = qEnvironmentVariableIsSet("TUNIX_LAUNCHER_TRACE");
    Stop running;
    QFutureWatcher<Results> filter;

    struct Publication {
        qint64 ns;
        int count;
        qsizetype length;
    };

    QList<Publication> publications;
    quint32 serial = 0;
    QString confirmation;
    std::function<void()> selection;

    explicit State(LauncherModel& model) : model(model) {
        QObject::connect(&apps, &Scanner::updated, &model, [this] {
            if (open && parentPath(query).isEmpty())
                schedule();
        });
        QObject::connect(&files, &Scanner::updated, &model, [this] {
            if (open)
                schedule();
        });
        QObject::connect(&filter, &QFutureWatcher<Results>::finished, &model, [this] {
            const bool cancelled = running->load(std::memory_order_relaxed);
            running.reset();
            auto value = filter.future().takeResult();
            if (!cancelled && open)
                publish(std::move(value));
            else if (open && dirty)
                schedule();
        });
        prefs.load();
        if (prefs.enabled("applications"))
            apps.request({});
    }

    ~State() {
        if (running)
            running->store(true, std::memory_order_relaxed);
    }

    void publish(Results value) {
        // Preserve the delegates in the overlapping prefix. A full reset
        // would rebuild the input-adjacent rows (and reload their icons)
        // on every keystroke, even when the leading hits have not moved.
        const int before = model.count();
        const int after = static_cast<int>(value.hits.size());
        if (after > before)
            model.beginInsertRows({}, before, after - 1);
        else if (after < before)
            model.beginRemoveRows({}, after, before - 1);
        results = std::move(value);
        if (after > before)
            model.endInsertRows();
        else if (after < before)
            model.endRemoveRows();
        const auto common = qMin(before, after);
        if (common)
            emit model.dataChanged(model.index(0), model.index(common - 1));
        pending = false;
        if (trace) {
            timespec now;
            clock_gettime(CLOCK_MONOTONIC, &now);
            publications.append(
                {now.tv_sec * 1'000'000'000LL + now.tv_nsec, model.count(), query.size()});
        }
        emit model.stateChanged();
        emit model.ready();
    }

    void schedule() {
        confirmation.clear();
        if (!open)
            return;
        if (!pending) {
            pending = true;
            emit model.stateChanged();
        }
        auto path = parentPath(query);
        const bool browser = !path.isEmpty() && prefs.enabled("files");
        if (browser)
            files.request(path);
        else
            files.clear();

        // No backlog of obsolete keystrokes. The next worker snapshots the
        // most recent query, providers and handles after its predecessor exits.
        dirty = true;
        if (running) {
            running->store(true, std::memory_order_relaxed);
            return;
        }
        auto catalog = browser ? files.snapshot() : apps.snapshot();
        if (!catalog && (browser || (prefs.enabled("applications") && path.isEmpty() &&
                                     !query.startsWith('>') && !query.startsWith('=') &&
                                     !query.startsWith('@'))))
            return;
        dirty = false;
        running = std::make_shared<std::atomic_bool>(false);
        Query input{query, catalog, prefs, windows, workspaces, running};
        filter.setFuture(QtConcurrent::run([input] { return search::search(input); }));
    }

    bool selectable(int row) const {
        return open && !pending && !selection && row >= 0 && row < model.count();
    }

    void save() const {
        if (!prefs.save())
            emit model.notice("Could not save launcher preferences");
    }
};

LauncherModel::LauncherModel(QObject* parent)
    : QAbstractListModel(parent), state_(std::make_unique<State>(*this)) {}

LauncherModel::~LauncherModel() = default;

int LauncherModel::rowCount(const QModelIndex& parent) const {
    return parent.isValid() ? 0 : static_cast<int>(state_->results.hits.size());
}

QHash<int, QByteArray> LauncherModel::roleNames() const {
    return {{Title, "title"},   {Markup, "markup"},     {Subtitle, "subtitle"},
            {Icon, "iconName"}, {Provider, "provider"}, {Secondary, "secondary"},
            {Pinned, "pinned"}, {Pinnable, "pinnable"}};
}

QVariant LauncherModel::data(const QModelIndex& index, int role) const {
    if (!index.isValid() || index.row() >= count())
        return {};
    const auto& entry = state_->results.at(index.row());
    switch (role) {
    case Title:
    case Qt::DisplayRole:
        return entry.title;
    case Markup:
        return highlight(entry.title, state_->results.needle, state_->accent.name());
    case Subtitle:
        return entry.subtitle;
    case Icon:
        if (entry.kind == Kind::File)
            return QMimeDatabase()
                .mimeTypeForFile(entry.title, QMimeDatabase::MatchExtension)
                .iconName();
        return entry.icon;
    case Provider:
        return provider(entry.kind);
    case Secondary:
        return secondary(entry.kind);
    case Pinned:
        return entry.kind == Kind::App && state_->prefs.pins.contains(entry.target);
    case Pinnable:
        return entry.kind == Kind::App;
    }
    return {};
}

bool LauncherModel::busy() const {
    return state_->pending;
}

QStringList LauncherModel::disabled() const {
    return state_->prefs.disabled;
}

QString LauncherModel::message() const {
    return state_->pending ? "Searching…" : state_->results.message;
}

QColor LauncherModel::accent() const {
    return state_->accent;
}

void LauncherModel::setAccent(QColor color) {
    state_->accent = color;
    if (count())
        emit dataChanged(index(0), index(count() - 1), {Markup});
    emit accentChanged();
}

void LauncherModel::begin(quint32 serial) {
    auto& s = *state_;
    s.open = true;
    s.serial = serial;
    s.prefs.load();
    if (s.prefs.enabled("applications")) {
        const auto indexed = s.apps.snapshot();
        s.apps.request({}, indexed && !indexed->watched);
    } else
        s.apps.clear();
    s.schedule();
}

void LauncherModel::end(bool accepted) {
    auto& s = *state_;
    if (!s.open)
        return;
    s.open = false;
    auto selection = std::exchange(s.selection, {});
    if (s.running)
        s.running->store(true, std::memory_order_relaxed);
    s.files.clear();
    s.handles.clear();
    s.windows.clear();
    s.workspaces.clear();
    s.confirmation.clear();
    s.query.clear();
    beginResetModel();
    s.results = {};
    s.pending = false;
    endResetModel();
    emit stateChanged();
    if (accepted && selection)
        selection();
    if (s.trace) {
        QByteArray records;
        for (const auto& value : std::as_const(s.publications)) {
            records.append("WCMODEL ")
                .append(QByteArray::number(s.serial))
                .append(' ')
                .append(QByteArray::number(value.length))
                .append(' ')
                .append(QByteArray::number(value.count))
                .append(' ')
                .append(QByteArray::number(value.ns))
                .append('\n');
        }
        fwrite(records.constData(), 1, records.size(), stderr);
    }
    s.publications.clear();
}

void LauncherModel::setTargets(const QVariantList& windows, const QVariantList& spaces) {
    auto& s = *state_;
    s.windows.clear();
    s.handles.clear();
    s.workspaces.clear();
    for (const auto& value : windows) {
        auto* task = value.value<QObject*>();
        if (!task)
            continue;
        const auto app = task->property("appId").toString();
        auto title = task->property("title").toString();
        if (title.isEmpty())
            title = app;
        if (title.isEmpty())
            continue;
        s.windows.emplaceBack(Kind::Window, title, app, app, QString::number(s.handles.size()),
                              app);
        s.handles.append(task);
    }
    for (const auto& value : spaces) {
        const auto row = value.toMap();
        const auto name = row.value("name").toString();
        const auto title = "Workspace " + QString::number(row.value("ordinal").toUInt() + 1);
        s.workspaces.emplaceBack(Kind::Workspace, title, "Switch to " + name, "view-grid",
                                 row.value("id").toString(), name);
    }
    s.schedule();
}

void LauncherModel::filter(const QString& text) {
    if (!state_->open || state_->query == text)
        return;
    state_->query = text;
    state_->schedule();
}

void LauncherModel::refresh() {
    if (!state_->open)
        return;
    state_->prefs.load();
    if (state_->prefs.enabled("applications"))
        state_->apps.request({}, true);
    else
        state_->apps.clear();
    const QString path = parentPath(state_->query);
    if (!path.isEmpty() && state_->prefs.enabled("files"))
        state_->files.request(path, true);
    state_->schedule();
}

void LauncherModel::configure() {
    if (!state_->open || state_->selection || !state_->prefs.enabled("settings"))
        return;
    state_->selection = [this] {
        if (!start(*this, "/usr/bin/tvvt-settings", {"--page", "launcher"}))
            emit notice("Unable to open TVVT Settings");
    };
    emit dismiss();
}

void LauncherModel::togglePin(int row) {
    if (!state_->selectable(row))
        return;
    const auto& entry = state_->results.at(row);
    if (entry.kind != Kind::App)
        return;
    if (!state_->prefs.pins.removeAll(entry.target))
        state_->prefs.pins.append(entry.target);
    state_->save();
    emit dataChanged(index(row), index(row), {Pinned});
}

QString LauncherModel::completion(int row) const {
    if (state_->selectable(row)) {
        const auto& entry = state_->results.at(row);
        if (entry.kind == Kind::Folder || entry.kind == Kind::File) {
            auto path = filePath(entry);
            if (entry.kind == Kind::Folder && !path.endsWith('/'))
                path += '/';
            return path;
        }
    }
    return {};
}

void LauncherModel::choose(int row, bool alternate, bool confirmed) {
    if (!state_->selectable(row))
        return;
    // Snapshot once. The directory, catalog and window list can all change
    // while waiting for the compositor to accept this opening's serial.
    const Entry entry = state_->results.at(row);
    const QString id = entry.target;
    // Never apply a confirmation to a replacement result after a refresh.
    if (confirmed && (entry.kind != Kind::Power || id != state_->confirmation))
        return;
    if (entry.kind == Kind::Power && id != "lock") {
        if ((id == "reboot" || id == "shutdown") && geteuid() != 0) {
            emit notice("Restart and shutdown require a root login");
            return;
        }
        if (!confirmed) {
            state_->confirmation = id;
            emit confirm(entry.title);
            return;
        }
    }
    // Wayland allows setting a selection only while we still have focus.
    if (entry.kind == Kind::Calculator)
        QGuiApplication::clipboard()->setText(id);
    // Resolve a weak reference now. The toplevel can go away between
    // requesting dismissal and receiving the compositor's acknowledgment.
    QPointer<QObject> task;
    if (entry.kind == Kind::Window)
        task = state_->handles.value(id.toInt());
    state_->selection = [this, entry, task, alternate] {
        const QString& id = entry.target;
        bool ok = true;
        switch (entry.kind) {
        case Kind::App:
            ok = start(*this, "/usr/libexec/tvvt-launch", {alternate ? "--new" : "--open", id},
                       true, [this, id] {
                           // Appearance may have cleared or disabled history
                           // while the helper was activating the application.
                           state_->prefs.load();
                           if (!state_->prefs.remember)
                               return;
                           auto& used = state_->prefs.recent[id];
                           used.last = QDateTime::currentMSecsSinceEpoch();
                           if (used.count < INT_MAX)
                               ++used.count;
                           state_->save();
                       });
            break;
        case Kind::Window:
            if (task)
                emit activateWindow(task);
            else
                ok = false;
            break;
        case Kind::Workspace:
            emit activateWorkspace(id);
            break;
        case Kind::Calculator:
            emit notice("Result copied");
            break;
        case Kind::Setting:
            ok = start(*this, "/usr/bin/tvvt-settings", {"--page", id});
            break;
        case Kind::Command:
            // Only the explicit '>' provider can construct a shell invocation.
            ok = alternate ? start(*this, "/bin/sh", {"-c", id})
                           : start(*this, "/usr/bin/tvvtt", {"-e", "/bin/sh", "-c", id});
            break;
        case Kind::Folder:
        case Kind::File:
            if (alternate)
                reveal(*this, filePath(entry));
            else
                ok = start(*this, "/usr/bin/xdg-open", {"--", filePath(entry)}, true);
            break;
        case Kind::Power:
            if (id == "reboot" || id == "shutdown")
                ok = start(*this, "/bin/" + id, {}, true);
            else
                emit sessionAction(id);
            break;
        }
        if (!ok)
            emit notice("Unable to activate selection");
    };
    emit dismiss();
}
} // namespace tunix::shell
