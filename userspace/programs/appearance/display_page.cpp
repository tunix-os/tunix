// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "display_page.hpp"
#include "display_layout.hpp"
#include <QtWidgets/QtWidgets>
#include <algorithm>
#include <cerrno>

namespace displays {
namespace {
using Manager = tvvt_display_manager_v1;

QString dimensions(QSize size) {
    return QString("%1 × %2").arg(size.width()).arg(size.height());
}

QString describe(int error) {
    switch (error) {
    case ESTALE:
        return "Displays changed. Review the new configuration.";
    case EBUSY:
        return "The desktop is busy. Try again after it becomes active.";
    case EACCES:
        return "Focus Settings on the active desktop and try again.";
    case ENXIO:
        return "Drag each display so it shares an edge with another display.";
    case EEXIST:
        return "Displays overlap. Drag them apart or use Mirror.";
    case ERANGE:
        return "The selected size or scale is outside the supported range.";
    case ENOTSUP:
        return "The display driver cannot use that combination.";
    default:
        return QString("Display configuration failed (%1).")
            .arg(QString::fromLocal8Bit(strerror(error)));
    }
}

// Keep the same logical-to-widget transform during a drag. Rescaling the
// diagram under the pointer makes a monitor jump as it crosses an edge.
class Diagram final : public QWidget {
    Heads& heads_;
    int current_ = -1;
    QTransform view_;
    QPointF offset_;
    bool dragging_ = false;

public:
    std::function<void(int)> selected;

    explicit Diagram(Heads& heads) : heads_(heads) {
        setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
        setMinimumHeight(170);
        setAccessibleName("Display arrangement");
        setToolTip("Drag a display to an edge of another display.");
    }

    void select(int index) {
        current_ = index;
        update();
    }

    void reset() {
        current_ = -1;
        dragging_ = false;
        update();
    }

private:
    void paintEvent(QPaintEvent*) override {
        QPainter painter(this);
        painter.setRenderHint(QPainter::Antialiasing);
        painter.setPen(Qt::NoPen);
        painter.setBrush(palette().alternateBase());
        painter.drawRoundedRect(rect(), 8, 8);
        QRectF bounds;
        for (const auto& h : std::as_const(heads_))
            if (h.independent())
                bounds = bounds.united(h.box());
        if (bounds.isEmpty() || width() <= 32 || height() <= 32)
            return;
        if (!dragging_) {
            qreal zoom =
                std::min((width() - 32) / bounds.width(), (height() - 32) / bounds.height());
            view_.reset();
            view_.translate(width() / 2., height() / 2.);
            view_.scale(zoom, zoom);
            view_.translate(-bounds.center().x(), -bounds.center().y());
        }
        for (int i = 0; i < heads_.size(); ++i) {
            const auto& h = heads_[i];
            if (!h.independent())
                continue;
            const bool selected = i == current_;
            const auto area = view_.mapRect(h.box()).adjusted(2, 2, -2, -2);
            if (area.isEmpty())
                continue;
            painter.save();
            painter.setClipRect(area.adjusted(-1, -1, 1, 1));
            painter.setPen(
                QPen(selected ? palette().highlight() : palette().mid(), selected ? 3 : 1));
            painter.setBrush(palette().base());
            painter.drawRoundedRect(area, 5, 5);
            painter.setPen(palette().text().color());
            auto title = font();
            title.setBold(true);
            title.setPixelSize(20);
            painter.setFont(title);
            auto label = QString::number(i + 1);
            if (h.role == Primary && area.width() >= 120)
                label += "  Primary";
            bool detail = area.width() > 100 && area.height() > 75;
            painter.drawText(area.translated(0, detail ? -13 : 0), Qt::AlignCenter, label);
            if (detail) {
                painter.setFont(font());
                painter.drawText(area.translated(0, 14), Qt::AlignCenter, dimensions(h.logical()));
            }
            painter.restore();
        }
    }

    void mousePressEvent(QMouseEvent* event) override {
        if (event->button() != Qt::LeftButton || !view_.isInvertible() || view_.m11() <= 0)
            return;
        auto point = view_.inverted().map(event->position());
        for (int i = 0; i < heads_.size(); ++i) {
            if (heads_[i].independent() && heads_[i].box().contains(point)) {
                offset_ = point - heads_[i].origin;
                dragging_ = true;
                selected(i);
                break;
            }
        }
    }

    void mouseMoveEvent(QMouseEvent* event) override {
        if (dragging_ && current_ >= 0 && current_ < heads_.size() &&
            snap(heads_, current_, view_.inverted().map(event->position()) - offset_,
                 8.0 / view_.m11()))
            update();
    }

    void mouseReleaseEvent(QMouseEvent*) override {
        dragging_ = false;
        update();
    }
};

Manager* bindDisplay() {
    auto* native = qApp->nativeInterface<QNativeInterface::QWaylandApplication>();
    auto* display = native ? native->display() : nullptr;
    if (!display)
        return nullptr;
    // Keep the focused client's identity. Only registry discovery uses a
    // private queue. All later events run through Qt's Wayland dispatch.
    auto* queue = wl_display_create_queue(display);
    if (!queue)
        return nullptr;
    static constexpr wl_registry_listener listener{
        [](void* state, wl_registry* registry, uint32_t id, const char* interface, uint32_t) {
            auto& result = *static_cast<Manager**>(state);
            if (!result && !strcmp(interface, tvvt_display_manager_v1_interface.name))
                result = static_cast<Manager*>(
                    wl_registry_bind(registry, id, &tvvt_display_manager_v1_interface, 1));
        },
        [](void*, wl_registry*, uint32_t) {}};
    Manager* manager = nullptr;
    if (auto* registry = wl_display_get_registry(display)) {
        wl_proxy_set_queue(reinterpret_cast<wl_proxy*>(registry), queue);
        wl_registry_add_listener(registry, &listener, &manager);
        if (wl_display_roundtrip_queue(display, queue) < 0 && manager) {
            tvvt_display_manager_v1_destroy(manager);
            manager = nullptr;
        }
        if (manager)
            wl_proxy_set_queue(reinterpret_cast<wl_proxy*>(manager), nullptr);
        wl_registry_destroy(registry);
    }
    wl_event_queue_destroy(queue);
    return manager;
}

class Page final : public QWidget {
    Manager* manager_ = nullptr;
    Heads heads_, incoming_;
    Diagram diagram_{heads_};
    QComboBox screen_, role_, resolution_, refresh_, orientation_, scale_, x11_;
    QWidget custom_;
    QSpinBox width_, height_;
    QLabel info_, policy_, status_;
    QPushButton identify_{"&Identify"}, arrange_{"Arrange automatically"}, reload_{"Reload"};
    QPushButton apply_{"&Apply"};
    uint32_t serial_ = 0, runningScale_ = 0;
    bool updating_ = false, pending_ = false, reading_ = false;

    Head& head() {
        return heads_[screen_.currentIndex()];
    }

    bool valid() const {
        return serial_ && screen_.currentIndex() >= 0 && !pending_ && !reading_;
    }

    void showEvent(QShowEvent* event) override {
        QWidget::showEvent(event);
        if (manager_)
            return;
        manager_ = bindDisplay();
        if (!manager_) {
            status_.setText("Display configuration is available in a TVVT desktop session.");
            return;
        }
        static constexpr tvvt_display_manager_v1_listener listener{
            [](void* data, Manager*, const char*, uint32_t running) {
                auto* page = static_cast<Page*>(data);
                page->runningScale_ = running;
                if (page->valid())
                    page->details();
            },
            [](void* data, Manager*, uint32_t index, const char* name, uint32_t role, int32_t x,
               int32_t y, uint32_t scale, uint32_t transform, uint32_t flags, uint32_t w,
               uint32_t h) {
                auto& draft = static_cast<Page*>(data)->incoming_;
                if (index == draft.size())
                    draft.append(Head{QString::fromUtf8(name),
                                      role,
                                      scale,
                                      transform,
                                      flags,
                                      QSize(w, h),
                                      QPoint(x, y),
                                      {},
                                      0,
                                      {}});
            },
            [](void* data, Manager*, uint32_t id, uint32_t mode, uint32_t w, uint32_t h,
               uint32_t refresh, uint32_t flags) {
                auto& draft = static_cast<Page*>(data)->incoming_;
                if (id < draft.size() && mode == draft[id].modes.size()) {
                    if (!mode)
                        draft[id].pixels = QSize(w, h);
                    draft[id].modes.append(Mode{QSize(w, h), refresh, flags});
                }
            },
            [](void* data, Manager*, uint32_t serial, uint32_t error, uint32_t x11) {
                static_cast<Page*>(data)->received(serial, error, x11);
            },
            [](void* data, Manager*) {
                auto* page = static_cast<Page*>(data);
                if (!page->pending_)
                    page->read();
            },
            [](void* data, Manager*, uint32_t status, uint32_t error) {
                static_cast<Page*>(data)->result(status, error);
            }};
        tvvt_display_manager_v1_add_listener(manager_, &listener, this);
        read();
    }

    void read() {
        if (!manager_ || reading_ || pending_)
            return;
        reading_ = true;
        incoming_.clear();
        enabled(false);
        tvvt_display_manager_v1_snapshot(manager_);
    }

    void received(unsigned serial, int error, unsigned policy) {
        reading_ = false;
        // An unplug can invalidate a read while TVVT is rolling back. The
        // next inventory replaces that transient error, but should leave
        // the outcome of an ordinary Apply visible.
        if (!serial_ && serial)
            status_.clear();
        serial_ = serial;
        if (!serial) {
            status_.setText(describe(error));
            reload_.setEnabled(true);
            return;
        }
        QScopedValueRollback guard(updating_, true);
        // Indices are local to a snapshot. A replug can change their order.
        const QString name = valid() ? head().name : QString{};
        int selected = -1;
        heads_.swap(incoming_);
        incoming_.clear();
        diagram_.reset();
        screen_.clear();
        for (int i = 0; i < heads_.size(); ++i) {
            const auto& h = heads_[i];
            screen_.addItem(QString("Display %1   ·   %2").arg(i + 1).arg(h.name));
            if (h.name == name || (selected < 0 && h.role == Primary))
                selected = i;
        }
        screen_.setCurrentIndex(std::clamp(selected, 0, int(heads_.size()) - 1));
        x11_.setCurrentIndex(policy);
        enabled(true);
        select();
    }

    void enabled(bool ok) {
        for (QWidget* control :
             QList<QWidget*>{&screen_, &diagram_, &role_, &resolution_, &refresh_, &orientation_,
                             &scale_, &custom_, &x11_, &identify_, &arrange_, &reload_, &apply_})
            control->setEnabled(ok);
    }

    void result(unsigned status, int error) {
        switch (status) {
        case TVVT_DISPLAY_MANAGER_V1_STATUS_REQUESTED:
            status_.setText("Confirm the preview on the desktop.");
            return;
        case TVVT_DISPLAY_MANAGER_V1_STATUS_PREVIEW:
            status_.setText("Keep the new layout or wait for automatic recovery.");
            return;
        case TVVT_DISPLAY_MANAGER_V1_STATUS_SAVED:
            status_.setText("Display settings saved.");
            break;
        case TVVT_DISPLAY_MANAGER_V1_STATUS_TEMPORARY:
            status_.setText(error == ENOTSUP
                                ? "Applied for this session. Monitor identity is unavailable."
                                : "Applied for this session. Could not save preferences.");
            break;
        case TVVT_DISPLAY_MANAGER_V1_STATUS_REVERTED:
            status_.setText("Previous display settings restored.");
            break;
        default:
            status_.setText(describe(error));
            break;
        }
        pending_ = false;
        read();
    }

    void select() {
        if (!valid())
            return;
        QScopedValueRollback guard(updating_, true);
        diagram_.select(screen_.currentIndex());
        const auto& h = head();
        role_.clear();
        role_.addItem("Primary display", Primary);
        if (heads_.size() > 1) {
            role_.addItem("Extend desktop", Extend);
            role_.addItem("Mirror primary", Mirror);
            if (h.flags & TVVT_DISPLAY_MANAGER_V1_FEATURES_DISABLE)
                role_.addItem("Turn off", Off);
        }
        role_.setCurrentIndex(role_.findData(h.role));
        role_.setEnabled(role_.count() > 1);
        resolution_.clear();
        bool custom = false;
        for (const auto& mode : h.modes) {
            custom |= mode.custom();
            if (resolution_.findData(mode.size) < 0)
                resolution_.addItem(
                    dimensions(mode.size) + (mode.preferred() ? "  (preferred)" : ""), mode.size);
            else if (mode.preferred())
                resolution_.setItemText(resolution_.findData(mode.size),
                                        dimensions(mode.size) + "  (preferred)");
        }
        if (custom)
            resolution_.addItem("Custom…");
        int row = resolution_.findData(h.pixels);
        resolution_.setCurrentIndex(row < 0 ? resolution_.count() - 1 : row);
        width_.setValue(h.pixels.width());
        height_.setValue(h.pixels.height());
        orientation_.setCurrentIndex(h.transform);
        scale_.clear();
        for (int percent : {100, 125, 150, 175, 200, 250})
            scale_.addItem(QString("%1%").arg(percent), percent * 120 / 100);
        if (scale_.findData(h.scale) < 0)
            scale_.addItem(QString("%1%").arg(h.scale * 100. / 120, 0, 'g', 4), h.scale);
        scale_.setCurrentIndex(scale_.findData(h.scale));
        scale_.setEnabled(h.independent());
        orientation_.setEnabled(h.role != Off);
        resolution_.setEnabled(h.role != Off && resolution_.count() > 1);
        rates();
        details();
    }

    void rates() {
        auto& h = head();
        const bool custom = !resolution_.currentData().isValid();
        custom_.setVisible(custom && h.role != Off);
        refresh_.clear();
        for (int i = 0; i < h.modes.size(); ++i) {
            const auto& m = h.modes[i];
            if (custom ? !m.custom() : m.size != h.pixels)
                continue;
            QString title =
                m.refresh ? QString("%1 Hz").arg(m.refresh / 1000., 0, 'g', 10) : "Automatic";
            if (refresh_.findText(title) >= 0) {
                if (i == h.selected)
                    refresh_.setItemData(refresh_.findText(title), i);
            } else
                refresh_.addItem(title, i);
        }
        int index = refresh_.findData(h.selected);
        refresh_.setCurrentIndex(std::max(0, index));
        refresh_.setEnabled(h.role != Off && refresh_.count() > 1);
        h.selected = refresh_.currentData().toInt();
    }

    void details() {
        const auto& h = head();
        QString text = h.role == Off      ? "This display will be blank."
                       : h.role == Mirror ? "The primary image will fit inside this display."
                                          : "Workspace   " + dimensions(h.logical());
        if (!h.millimeters.isEmpty())
            text += "     ·     " + dimensions(h.millimeters) + " mm";
        info_.setText(text);
        uint32_t reference = 120;
        if (x11_.currentIndex())
            for (const auto& item : std::as_const(heads_))
                if (item.role == Primary)
                    reference = item.scale;
        QString note =
            x11_.currentIndex()
                ? "X11 uses one desktop DPI based on the primary display. Older apps may look small."
                : "TVVT enlarges X11 windows on each display. Text may look softer.";
        if (runningScale_ && reference != runningScale_)
            note += " Sign out and back in to change the running X11 server.";
        policy_.setText(note);
        diagram_.update();
    }

    void modify(QObject* sender) {
        if (updating_ || !valid())
            return;
        QScopedValueRollback guard(updating_, true);
        auto& h = head();
        const auto prior = h.independent() ? h.box() : QRectF{};
        if (sender == &role_) {
            unsigned role = role_.currentData().toUInt();
            if (role == Primary) {
                for (auto& peer : heads_)
                    if (peer.role == Primary)
                        peer.role = Extend;
            } else if (h.role == Primary) {
                auto peer = std::find_if(heads_.begin(), heads_.end(), [&h](const Head& item) {
                    return &item != &h && item.independent();
                });
                if (peer == heads_.end())
                    peer = std::find_if(heads_.begin(), heads_.end(),
                                        [&h](const Head& item) { return &item != &h; });
                if (peer != heads_.end())
                    peer->role = Primary;
            }
            h.role = role;
        } else if (sender == &resolution_) {
            h.pixels = resolution_.currentData().isValid() ? resolution_.currentData().toSize()
                                                           : QSize(width_.value(), height_.value());
            width_.setValue(h.pixels.width());
            height_.setValue(h.pixels.height());
            rates();
        } else if (sender == &width_ || sender == &height_) {
            h.pixels = {width_.value(), height_.value()};
        } else if (sender == &refresh_) {
            h.selected = refresh_.currentData().toInt();
        } else if (sender == &scale_) {
            h.scale = scale_.currentData().toUInt();
        } else if (sender == &orientation_) {
            h.transform = orientation_.currentIndex();
        }
        reflow(heads_, screen_.currentIndex(), prior);
        if (sender == &role_)
            select();
        details();
        status_.clear();
    }

    void submit() {
        if (!valid())
            return;
        // Alt+A can arrive before the edited field loses focus. Commit its
        // pending text while the valueChanged handlers can still reflow peers.
        if (custom_.isVisible()) {
            width_.interpretText();
            height_.interpretText();
        }
        pending_ = true;
        enabled(false);
        for (int i = 0; i < heads_.size(); ++i) {
            const auto& h = heads_[i];
            tvvt_display_manager_v1_stage(manager_, i, h.selected, h.pixels.width(),
                                          h.pixels.height(), h.role, h.origin.x(), h.origin.y(),
                                          h.scale, h.transform);
        }
        tvvt_display_manager_v1_apply(manager_, serial_, x11_.currentIndex());
    }

public:
    Page() {
        // Keep rollback messages and Apply reachable even when a high
        // preview scale has made the logical work area very small.
        auto* page = new QVBoxLayout(this);
        page->setContentsMargins(0, 0, 0, 0);
        auto* scroll = new QScrollArea;
        scroll->setWidgetResizable(true);
        scroll->setFrameShape(QFrame::NoFrame);
        auto* content = new QWidget;
        auto* form = new QFormLayout(content);
        form->setContentsMargins(22, 8, 22, 4);
        form->setVerticalSpacing(6);
        form->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
        scroll->setWidget(content);
        page->addWidget(scroll, 1);
        form->addRow(&diagram_);
        auto* buttons = new QHBoxLayout;
        auto* hint = new QLabel("Drag displays to align their edges.");
        hint->setWordWrap(true);
        buttons->addWidget(hint, 1);
        buttons->addWidget(&identify_);
        buttons->addWidget(&arrange_);
        form->addRow(buttons);
        form->addRow("&Display", &screen_);
        form->addRow("Display &role", &role_);
        form->addRow("Resol&ution", &resolution_);
        auto* pixels = new QHBoxLayout(&custom_);
        pixels->setContentsMargins(0, 0, 0, 0);
        width_.setRange(1, INT_MAX / 4); // XRGB row length in bytes.
        height_.setRange(1, INT_MAX);
        width_.setAccessibleName("Width in pixels");
        height_.setAccessibleName("Height in pixels");
        pixels->addWidget(&width_);
        pixels->addWidget(new QLabel("×"));
        pixels->addWidget(&height_);
        pixels->addWidget(new QLabel("pixels"));
        custom_.hide();
        form->addRow(&custom_);
        form->addRow("Refresh ra&te", &refresh_);
        orientation_.addItems({"Normal", "90°", "180°", "270°"});
        form->addRow("&Orientation", &orientation_);
        form->addRow("&Scale", &scale_);
        form->addRow(&info_);
        x11_.addItems({"Scaled by TVVT", "Applications scale themselves"});
        form->addRow("Legacy &X11 apps", &x11_);
        policy_.setWordWrap(true);
        form->addRow(&policy_);
        auto* actions = new QHBoxLayout;
        status_.setWordWrap(true);
        actions->addWidget(&status_, 1);
        actions->addWidget(&reload_);
        actions->addWidget(&apply_);
        actions->setContentsMargins(22, 4, 22, 8);
        page->addLayout(actions);
        diagram_.selected = [this](int index) { screen_.setCurrentIndex(index); };
        connect(&screen_, &QComboBox::currentIndexChanged, this, [this] {
            if (!updating_)
                select();
        });
        for (auto* box : {&role_, &resolution_, &refresh_, &orientation_, &scale_, &x11_})
            connect(box, &QComboBox::currentIndexChanged, this, [this, box] { modify(box); });
        for (auto* spin : {&width_, &height_}) {
            spin->setKeyboardTracking(false);
            connect(spin, &QSpinBox::valueChanged, this, [this, spin] { modify(spin); });
        }
        connect(&arrange_, &QPushButton::clicked, this, [this] {
            arrange(heads_);
            diagram_.update();
        });
        connect(&identify_, &QPushButton::clicked, this, [this] {
            if (valid())
                tvvt_display_manager_v1_identify(manager_, serial_);
        });
        connect(&apply_, &QPushButton::clicked, this, &Page::submit);
        connect(&reload_, &QPushButton::clicked, this, [this] {
            status_.clear();
            read();
        });
        enabled(false);
    }

    ~Page() override {
        if (manager_)
            tvvt_display_manager_v1_destroy(manager_);
    }
};
} // namespace
} // namespace displays

QWidget* displayPage() {
    return new displays::Page;
}
