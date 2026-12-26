// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "frame.h"
#include <QApplication>
#include <QPainter>
#include <QTimer>
#include <QWidget>

class Window : public QWidget {
public:
    bool changed = false;

    void paintEvent(QPaintEvent*) override {
        QPainter painter(this);
        painter.fillRect(rect(), QColor(changed ? 0x18649b : 0x183552));
        painter.setPen(Qt::white);
        painter.setFont(QFont("DejaVu Sans", 14));
        painter.drawText(rect(), Qt::AlignCenter, changed ? "Qt 6 on Tunix" : "Linux / Wayland");
    }
};

int main(int argc, char** argv) {
    const bool check = argc > 1 && !strcmp(argv[1], "--check");
    QApplication app(argc, argv);
    Window window;
    window.resize(260, 120);
    window.show();
    QTimer checkFrame;
    // Only the automated capture waits for compositor frames. A window
    // opened interactively repaints once and then idles in the event loop.
    checkFrame.setSingleShot(!check);
    QObject::connect(&checkFrame, &QTimer::timeout, [&] {
        if (!window.changed && (!check || frame_visible(0x183552))) {
            window.changed = true;
            window.update();
        } else if (check && window.changed && frame_visible(0x18649b)) {
            puts("Linux Qt: Wayland title and repaint passed");
            app.quit();
        }
    });
    checkFrame.start(40);
    if (check)
        QTimer::singleShot(5000, [] { QCoreApplication::exit(1); });
    return app.exec();
}
