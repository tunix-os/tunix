// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors
#pragma once

#include "display_control.h"
#include <QPoint>
#include <QRectF>
#include <QString>
#include <QVector>
#include <climits>

namespace displays {

enum Role {
    Off = TVVT_DISPLAY_MANAGER_V1_ROLE_OFF,
    Primary = TVVT_DISPLAY_MANAGER_V1_ROLE_PRIMARY,
    Extend = TVVT_DISPLAY_MANAGER_V1_ROLE_EXTEND,
    Mirror = TVVT_DISPLAY_MANAGER_V1_ROLE_MIRROR
};

struct Mode {
    QSize size;
    unsigned refresh; ///< Millihertz. Zero means the provider chooses.
    unsigned flags;

    bool custom() const {
        return flags & TVVT_DISPLAY_MANAGER_V1_MODE_FLAGS_CUSTOM;
    }

    bool preferred() const {
        return flags & TVVT_DISPLAY_MANAGER_V1_MODE_FLAGS_PREFERRED;
    }
};

struct Head {
    QString name;
    unsigned role, scale, transform, flags;
    QSize millimeters;
    QPoint origin;
    QVector<Mode> modes;
    int selected = 0;
    QSize pixels;

    bool independent() const {
        return role == Primary || role == Extend;
    }

    QSize logical() const {
        // Match wlroots' truncation after float division at fractional scale.
        const auto size = transform % 2 ? pixels.transposed() : pixels;
        if (!scale)
            return {0, 0};
        const float factor = float(scale) / 120;
        const float w = size.width() / factor, h = size.height() / factor;
        if (w >= float(INT_MAX) || h >= float(INT_MAX))
            return {0, 0};
        return {int(w), int(h)};
    }

    QRectF box() const {
        return {origin, logical()};
    }
};

using Heads = QVector<Head>;

/// Keep edge attachment while resizing or rotating a member. Fall back to a
/// reachable row if the old constraints cannot all be satisfied.
void reflow(Heads& heads, int changed, QRectF previous);
void arrange(Heads& heads);
/// Snap a dragged monitor to the closest exposed edge. Origins are logical.
bool snap(Heads& heads, int selected, QPointF candidate, qreal tolerance);

} // namespace displays
