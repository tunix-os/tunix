// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <QApplication>
#include <QPainter>
#include <QProxyStyle>
#include <QStyleOption>
#include <QStylePlugin>

/// Customize only binary indicators. Preserve native focus, keyboard,
/// accessibility and tri-state behavior, and leave radio buttons alone.
class TunixStyle final : public QProxyStyle {
public:
    TunixStyle() : QProxyStyle("Fusion") {}

    int pixelMetric(PixelMetric metric, const QStyleOption* option,
                    const QWidget* widget) const override {
        if (metric == PM_IndicatorWidth && switches())
            return 2 * QProxyStyle::pixelMetric(PM_IndicatorHeight, option, widget);
        return QProxyStyle::pixelMetric(metric, option, widget);
    }

    void drawPrimitive(PrimitiveElement element, const QStyleOption* option, QPainter* painter,
                       const QWidget* widget) const override {
        if (element != PE_IndicatorCheckBox || !option || !switches() ||
            option->state.testFlag(State_NoChange)) {
            QProxyStyle::drawPrimitive(element, option, painter, widget);
            return;
        }
        const bool on = option->state.testFlag(State_On);
        const QRectF box(option->rect);
        const auto radius = box.height() / 2;
        painter->save();
        painter->setRenderHint(QPainter::Antialiasing);
        painter->setPen(Qt::NoPen);
        if (!option->state.testFlag(State_Enabled))
            painter->setOpacity(painter->opacity() * 0.5);
        painter->setBrush(on ? option->palette.highlight() : option->palette.mid());
        painter->drawRoundedRect(box, radius, radius);
        const bool right = on != (option->direction == Qt::RightToLeft);
        const auto x = right ? box.right() - radius : box.left() + radius;
        painter->setBrush(on ? option->palette.highlightedText() : option->palette.windowText());
        painter->drawEllipse(QPointF(x, box.center().y()), radius * .7, radius * .7);
        painter->restore();
    }

private:
    static bool switches() {
        return qApp->property("tvvtSwitchIndicators").toBool();
    }
};

class TunixStylePlugin final : public QStylePlugin {
    Q_OBJECT
    Q_PLUGIN_METADATA(IID "org.qt-project.Qt.QStyleFactoryInterface" FILE "style.json")
public:
    QStyle* create(const QString& key) override {
        return key.compare("TVVT", Qt::CaseInsensitive) == 0 ? new TunixStyle : nullptr;
    }
};

#include "switches.moc"
