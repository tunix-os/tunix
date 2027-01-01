// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "shell_content.hpp"
#include <QFile>
#include <QQmlComponent>
#include <QQmlContext>
#include <QQmlEngine>
#include <memory>

namespace tunix::shell {

QString ShellContent::replace(const QString& source, const QString& file, QObject* model) {
    auto* engine = qmlEngine(this);
    if (!engine || !model)
        return "Widget context unavailable";

    QByteArray data = source.toUtf8();
    if (source.isEmpty()) {
        QFile input(file);
        if (!input.open(QIODevice::ReadOnly))
            return input.errorString();
        data = input.readAll();
    }

    // Compile the new bytes even if this path was loaded before. Never clear
    // the shared engine's cache: other panels and singletons are still live.
    const auto url = QUrl::fromLocalFile(file);
    QQmlComponent component(engine);
    component.setData(data, url);
    if (!component.isReady())
        return component.isError() ? component.errorString() : "Imports must be available locally";

    auto context = std::make_unique<QQmlContext>(engine->rootContext());
    context->setContextObject(model);
    // Scope diagnostics to this component and its synchronous construction.
    // A warning from another window must not invalidate the candidate.
    QString error;
    QObject scope;
    connect(engine, &QQmlEngine::warnings, &scope, [&](const QList<QQmlError>& warnings) {
        for (const auto& warning : warnings) {
            if (warning.url() == url && error.isEmpty())
                error = warning.toString();
        }
    });
    std::unique_ptr<QObject> candidate(component.beginCreate(context.get()));
    auto* next = qobject_cast<QQuickItem*>(candidate.get());
    if (next) {
        next->setParentItem(this);
        next->setSize(size());
    }
    component.completeCreate();
    if (component.isError())
        return component.errorString();
    if (!next)
        return "The root must be a Qt Quick Item";
    if (!error.isEmpty())
        return error;

    // Publish only after initial bindings and Component.onCompleted ran.
    // Retire off the calling stack in case an old handler initiated reload.
    if (current_) {
        current_->disconnect(this);
        current_->setParentItem(nullptr);
        current_->deleteLater();
    }
    context.release()->setParent(next);
    candidate.release()->setParent(this);
    current_ = next;
    connect(next, &QQuickItem::implicitWidthChanged, this,
            [this] { setImplicitWidth(current_->implicitWidth()); });
    setImplicitWidth(next->implicitWidth());
    return {};
}

void ShellContent::geometryChange(const QRectF& next, const QRectF& previous) {
    QQuickItem::geometryChange(next, previous);
    if (current_)
        current_->setSize(next.size());
}

} // namespace tunix::shell
