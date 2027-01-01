// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "layout_store.hpp"
#include "widget_catalog.hpp"

#include <QCoreApplication>
#include <QDir>
#include <QJSEngine>
#include <QJsonArray>
#include <QJsonDocument>
#include <QSaveFile>
#include <QTemporaryDir>
#include <cassert>

using namespace tunix::shell;

static void settle() {
    QTimer::singleShot(250, QCoreApplication::instance(), &QCoreApplication::quit);
    QCoreApplication::exec();
}

int main(int argc, char** argv) {
    QCoreApplication app(argc, argv);
    QJSEngine js;
    for (auto name : {"Geometry.js", "Layout.js", "geometry.js"}) {
        QFile file(":/tvvt/" + QString(name));
        assert(file.open(QIODevice::ReadOnly));
        auto result = js.evaluate(QString::fromUtf8(file.readAll()), name);
        if (result.isError())
            qFatal("%s: %s", qPrintable(result.toString()),
                   qPrintable(result.property("stack").toString()));
    }
    QTemporaryDir home(QDir::currentPath() + "/layout-XXXXXX");
    assert(home.isValid());
    qputenv("XDG_CONFIG_HOME", home.path().toUtf8());
    qputenv("XDG_DATA_HOME", home.filePath("share").toUtf8());
    WidgetCatalog catalog;
    auto lookup = [&](const QString& id) -> QVariantMap {
        for (const auto& entry : catalog.entries())
            if (entry.toMap()["type"] == id)
                return entry.toMap();
        return {};
    };
    const auto package = home.filePath("share/tvvt-shell/widgets/test-clock/");
    assert(QDir().mkpath(package));
    auto put = [&](const QString& name, const QByteArray& body) {
        QSaveFile file(package + name);
        assert(file.open(QIODevice::WriteOnly));
        assert(file.write(body) == body.size() && file.commit());
    };
    put("widget.json", R"({"api":1,"id":"test-clock","name":"Test clock","kind":"qml"})");
    put("main.qml", "import QtQuick\nItem {}");
    settle();
    const auto key = QStringLiteral("ext.test-clock");
    assert(catalog.sourceText(key) == "import QtQuick\nItem {}");
    const auto enabled = lookup(key);
    assert(enabled["source"] == package + "main.qml");
    put("main.qml", "import QtQuick\nItem { width:320 }");
    settle();
    assert(lookup(key)["revision"] != enabled["revision"]);
    put("widget.json",
        R"({"api":1,"id":"test-clock","name":"Test","kind":"value","metric":"exec"})");
    settle();
    assert(lookup(key).isEmpty());
    put("widget.json",
        R"({"api":1,"id":"test-clock","name":"Test","kind":"value","metric":"clock"})");
    settle();
    assert(lookup(key)["metric"] == "clock" && !lookup(key).contains("source"));
    put("widget.json", R"({"api":1,"id":"test-clock","name":"Options","kind":"qml","options":[
        {"key":"x","type":"integer","label":"X","min":1,"max":4,"default":5}]})");
    settle();
    assert(lookup(key).isEmpty());
    put("widget.json", R"({"api":1,"id":"test-clock","name":"Options","kind":"qml","options":[
        {"key":"x","type":"integer","label":"X","min":1,"max":4,"default":2},
        {"key":"tone","type":"choice","label":"Tone","choices":["Light","Dark"],"default":"Dark"},
        {"key":"title","type":"text","label":"Title","default":"Example"},
        {"key":"show","type":"toggle","label":"Show","default":true}]})");
    settle();
    auto fields = lookup(key)["options"].toList();
    assert(fields.size() == 4);
    const auto options = catalog.resolve(
        fields, {{"x", 1.5}, {"tone", "Red"}, {"show", false}, {"title", "Local"}, {"extra", 5}});
    assert(options.size() == 4 && options["x"] == 2 && options["tone"] == "Dark" &&
           options["title"] == "Local" && !options["show"].toBool());
    assert(catalog.resolve(fields, {{"x", 4}})["x"] == 4);
    LayoutStore store;
    auto stock = store.document();
    auto bar = stock["panels"].toArray().first().toObject();
    assert(bar["height"] == 30);
    store.followStyle("bloom");
    assert(store.document()["panels"].toArray().first().toObject()["edge"] == "bottom");
    store.followStyle("vector");
    store.begin();
    assert(store.editing() && !store.dirty() && !store.canUndo());
    auto invalid = stock;
    invalid["panels"] = QJsonArray{bar, bar};
    assert(!store.preview(invalid));
    invalid["panels"] =
        QJsonArray{QJsonObject{{"id", "a"}, {"zones", QJsonObject{{"wrong", QJsonArray{}}}}}};
    assert(!store.preview(invalid));
    assert(store.document() == stock);
    assert(store.preset("orbit"));
    auto custom = store.document();
    assert(custom["panels"].toArray().first().toObject()["height"] == 40);
    assert(!store.exportFile(home.filePath("tvvt-shell/layout.json")));
    assert(!store.exportFile(home.filePath("tvvt-shell/../tvvt-shell/layout.previous.json")));
    assert(!store.saveAs("../outside"));
    assert(store.saveAs("Test layout") && !store.saveAs("Test layout"));
    assert(!store.load("../layout"));
    const auto dest = home.filePath("export.json");
    assert(store.exportFile(dest) && !store.exportFile(dest));
    assert(!store.exportFile("relative.json") && store.importFile(dest));
    assert(!store.preset("missing"));
    store.undo();
    assert(store.document() == stock && !store.dirty());
    store.redo();
    assert(store.document() == custom);
    auto slide = custom;
    for (int i = 0; i < 100; ++i) {
        slide["wallpaper"] = QJsonObject{{"color", QString("#%1").arg(i, 6, 16, QChar('0'))}};
        assert(store.preview(slide, "slider"));
    }
    store.undo();
    assert(store.document() == custom && store.canRedo());
    assert(store.apply());
    store.followStyle("bloom");
    assert(store.document() == custom && !store.editing());
    LayoutStore restart;
    assert(restart.document() == custom);
    store.begin();
    assert(store.restore() && store.document() == stock);
    assert(store.load("Test layout") && store.document() == custom);
    store.cancel();
    const auto path = home.filePath("tvvt-shell/layout.json");
    auto replace = [&](const QByteArray& bytes) {
        QSaveFile file(path);
        assert(file.open(QIODevice::WriteOnly));
        assert(file.write(bytes) == bytes.size() && file.commit());
    };
    replace("{bad");
    settle();
    assert(!store.error().isEmpty() && store.document() == custom);
    LayoutStore fallback;
    assert(!fallback.error().isEmpty() && fallback.document() == stock);
    replace(QJsonDocument(slide).toJson());
    settle();
    assert(store.error().isEmpty() && store.document() == slide);
    store.begin();
    assert(store.preset("vector"));
    replace(QJsonDocument(custom).toJson());
    // Test the race before the filesystem notification is delivered.
    assert(!store.apply() && store.conflict() && store.editing());
    store.cancel();
    assert(store.document() == custom && !store.conflict());
    store.begin();
    assert(store.preset("bloom"));
    QFile file(path);
    assert(file.open(QIODevice::WriteOnly));
    const auto bytes = QJsonDocument(stock).toJson();
    assert(file.write(bytes) == bytes.size());
    file.close();
    settle();
    assert(store.conflict() && !store.apply());
    store.cancel();
    assert(store.document() == stock);
    store.begin();
    assert(store.useTheme() && store.dirty() && store.followsTheme());
    store.undo();
    assert(!store.dirty() && !store.followsTheme() && store.document() == stock);
    store.redo();
    store.cancel();
    assert(QFileInfo::exists(path) && !store.followsTheme());
    store.begin();
    assert(store.useTheme());
    store.followStyle("orbit");
    assert(store.document() == custom && store.apply() && !QFileInfo::exists(path));
    assert(store.followsTheme());
    store.followStyle("bloom");
    // A newly written, incomplete override must leave the current theme
    // visible even if an older, different layout is available for recovery.
    const auto themed = store.document();
    assert(themed != stock);
    replace("{");
    settle();
    assert(store.followsTheme() && store.document() == themed && !store.error().isEmpty());
    replace(QJsonDocument(stock).toJson());
    settle();
    assert(!store.followsTheme() && QFile::remove(path));
    settle();
    assert(store.document()["panels"].toArray().first().toObject()["edge"] == "bottom");
    qInfo(
        "PASS: presets, layout validation, undo, atomic replace, conflicts, rollback and file watches");
}
