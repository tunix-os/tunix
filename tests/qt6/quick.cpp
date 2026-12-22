// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <QtCore/QElapsedTimer>
#include <QtCore/QTimer>
#include <QtGui/QGuiApplication>
#include <QtGui/QImage>
#include <QtQml/private/qqmldata_p.h>
#include <QtQml/private/qv4executablecompilationunit_p.h>
#include <QtQml/private/qv4function_p.h>
#include <QtQuick/QQuickItem>
#include <QtQuick/QQuickView>
#include <QtQuickControls2/QQuickStyle>
#include <cstdio>

#define CHECK(expr)                                                                                \
    do {                                                                                           \
        if (!(expr))                                                                               \
            qFatal("%s:%d: %s", __FILE__, __LINE__, #expr);                                        \
    } while (0)

// Sample the application's own surface. A successful frame callback by itself
// does not prove that a changed pixel reached the scene graph.
static void checkPixel(QQuickView& window, QColor expected) {
    const auto image = window.grabWindow();
    CHECK(!image.isNull());
    const auto pixel = image.pixelColor(12, 12);
    if (pixel != expected)
        qFatal("Qt Quick expected %s got %s", qPrintable(expected.name()),
               qPrintable(pixel.name()));
    // A correct clear and a missing alpha atlas still give the right corner
    // color. Check actual ink in the band reserved for the white Text item.
    unsigned ink = 0;
    for (int y = 0; y < image.height() / 4; ++y)
        for (int x = 0; x < image.width(); ++x) {
            const auto c = image.pixelColor(x, y);
            if (c.red() > 210 && c.green() > 210 && c.blue() > 210)
                ++ink;
        }
    CHECK(ink > 8);
}

int main(int argc, char** argv) {
    setvbuf(stdout, nullptr, _IONBF, 0);
    QElapsedTimer timer;
    timer.start();
    QGuiApplication app(argc, argv);
    const bool gpu = app.arguments().contains("egl");
    auto backend = gpu ? QSGRendererInterface::OpenGL : QSGRendererInterface::Software;
    if (gpu)
        QQuickWindow::setGraphicsApi(backend);
    else
        QQuickWindow::setSceneGraphBackend("software");
    QQuickStyle::setStyle("Basic");
    QQuickView view;
    view.setSource(QUrl("qrc:/qt/qml/Tunix/Probe/Panel.qml"));
    CHECK(view.status() == QQuickView::Ready);
    auto* panel = view.rootObject();
    CHECK(panel && panel->property("answer").toInt() == 42);
    const auto* data = QQmlData::get(panel);
    CHECK(data && data->compilationUnit);
    bool aot = false;
    for (const auto* f : data->compilationUnit->runtimeFunctions)
        if (f && f->kind == QV4::Function::AotCompiled)
            aot = true;
    CHECK(aot);
    int stage = 0;
    QTimer::singleShot(12000, &app, [] { qFatal("Qt Quick frame timeout"); });
    QObject::connect(
        &view, &QQuickWindow::frameSwapped, &app,
        [&] {
            if (!view.isExposed() || stage == 2)
                return;
            CHECK(view.rendererInterface()->graphicsApi() == backend);
            if (!stage) {
                printf("Qt Quick Controls %s AOT first frame us=%lld\n",
                       gpu ? "OpenGL" : "software",
                       static_cast<long long>(timer.nsecsElapsed() / 1000));
                stage = 1;
                checkPixel(view, QColor("#3355aa"));
                CHECK(panel->setProperty("selected", true));
            } else {
                stage = 2;
                checkPixel(view, QColor("#117766"));
                puts("Qt Quick scene update passed");
                app.quit();
            }
        },
        Qt::QueuedConnection);
    view.show();
    CHECK(!app.exec() && stage == 2);
}
