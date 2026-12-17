// SPDX-License-Identifier: GPL-2.0-or-later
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
            CHECK(renderer);
            printf("Qt GL renderer %s\n", renderer);
            CHECK(QByteArray(reinterpret_cast<const char*>(renderer)).toLower().contains("virgl"));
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
