// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <QtCore/QTimer>
#include <QtCore/QElapsedTimer>
#include <QtGui/QKeyEvent>
#include <QtGui/QFontDatabase>
#include <QtGui/QOpenGLContext>
#include <QtGui/QOpenGLFunctions>
#include <QtGui/QPainter>
#include <QtGui/QScreen>
#include <QtGui/QWindow>
#include <QtWidgets/QApplication>
#include <QtWidgets/QWidget>
#include <QtWidgets/QStyle>
#include <cstdio>

#define CHECK(expr)                                                                                \
    do {                                                                                           \
        if (!(expr))                                                                               \
            qFatal("%s:%d: %s", __FILE__, __LINE__, #expr);                                        \
    } while (0)

class Widget final : public QWidget {
public:
    int paints = 0;
    bool key = false;

    void keyPressEvent(QKeyEvent* event) override {
        if (event->key() == Qt::Key_A && event->text() == "a")
            key = true;
    }

    void paintEvent(QPaintEvent*) override {
        QPainter painter(this);
        painter.fillRect(rect(), QColor(53, 106, 179));
        painter.setPen(Qt::white);
        painter.drawText(rect(), Qt::AlignCenter, QString::fromUtf8("Tunix · Qt Widgets"));
        ++paints;
    }
};

int main(int argc, char** argv) {
    setvbuf(stdout, nullptr, _IONBF, 0);
    puts("Qt GUI initializing");
    QElapsedTimer startup;
    startup.start();
    QApplication app(argc, argv);
    printf("Qt QApplication setup us=%lld\n", (long long)(startup.nsecsElapsed() / 1000));
    CHECK(QGuiApplication::platformName().startsWith("wayland"));
    CHECK(QGuiApplication::primaryScreen());
    for (auto* output : QGuiApplication::screens()) {
        const auto size = output->size();
        CHECK(!size.isEmpty());
        printf("Qt display %s %dx%d dpr=%.2f\n", qPrintable(output->name()), size.width(),
               size.height(), output->devicePixelRatio());
    }
    CHECK(!QFontDatabase::families().isEmpty());
    const bool follow = app.arguments().contains("--follow-fonts");
    if (follow || app.arguments().contains("--fonts")) {
        app.processEvents();
        QWidget existing;
        if (follow) {
            const auto initial = existing.font();
            // Ask an existing widget, so reading only the platform theme's
            // latest values cannot give a false positive on a stale widget.
            QTimer check;
            QObject::connect(&check, &QTimer::timeout, &app, [&] {
                if (existing.font().family() != initial.family() ||
                    existing.font().pixelSize() != initial.pixelSize())
                    app.quit();
            });
            check.start(100);
            QTimer::singleShot(60000, &app, &QCoreApplication::quit);
            app.exec();
        }
        const auto ui = existing.font();
        const auto fixed = QFontDatabase::systemFont(QFontDatabase::FixedFont);
        const char* mode = follow ? "Live" : "New";
        const auto* style = existing.style();
        printf("%s Qt base %s switch=%d\n", mode,
               qPrintable(existing.palette().base().color().name()),
               style->pixelMetric(QStyle::PM_IndicatorWidth) >
                   style->pixelMetric(QStyle::PM_IndicatorHeight));
        printf("%s Qt UI font %s %dpx\n%s Qt fixed font %s %dpx\n", mode, qPrintable(ui.family()),
               ui.pixelSize(), mode, qPrintable(fixed.family()), fixed.pixelSize());
        return 0;
    }
    Widget widget;
    widget.resize(480, 260);
    widget.show();
    QTimer::singleShot(10000, &app, [] { qFatal("Qt presentation timeout"); });
    QTimer::singleShot(250, &app, [&] {
        CHECK(widget.windowHandle()->isExposed() && widget.paints > 0);
        puts("Qt Widgets raster frame");
        widget.resize(570, 312);
        widget.update();
    });
    QWindow window;
    QOpenGLContext context;
    QTimer::singleShot(1000, &app, [&] {
        CHECK(widget.paints > 1 && widget.key);
        if (!app.arguments().contains("egl")) {
            app.quit();
            return;
        }
        window.setSurfaceType(QSurface::OpenGLSurface);
        QSurfaceFormat format;
        format.setRenderableType(QSurfaceFormat::OpenGLES);
        format.setVersion(2, 0);
        window.setFormat(format);
        window.resize(440, 240);
        window.show();
        context.setFormat(format);
        QElapsedTimer setup;
        setup.start();
        CHECK(context.create());
        printf("Qt context setup us=%lld\n", (long long)(setup.nsecsElapsed() / 1000));
        QTimer::singleShot(250, &app, [&] {
            CHECK(window.isExposed() && context.makeCurrent(&window));
            auto* gl = context.functions();
            const auto* renderer = gl->glGetString(GL_RENDERER);
            CHECK(renderer && *renderer);
            printf("Qt GL renderer %s\n", renderer);
            gl->glClearColor(0.25f, 0.75f, 0.5f, 1);
            gl->glClear(GL_COLOR_BUFFER_BIT);
            context.swapBuffers(&window);
            CHECK(gl->glGetError() == GL_NO_ERROR);
            context.doneCurrent();
            puts("Qt Wayland EGL frame");
            QTimer::singleShot(500, &app, &QApplication::quit);
        });
    });
    CHECK(app.exec() == 0);
    puts("Qt Wayland presentation passed");
}
