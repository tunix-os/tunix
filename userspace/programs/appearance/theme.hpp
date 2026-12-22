// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <QtCore/QVariantMap>
#include <QtGui/QColor>

/// Shared semantic colors for the TVVT shell and Qt settings controls.
inline QVariantMap shellColors(const QString& name) {
    const bool light = name == "bloom", compact = name == "vector";
    return {
        {"canvas", QColor(light     ? "#edf0fc"
                          : compact ? "#10191e"
                                    : "#131622")},
        {"raised", QColor(light     ? "#ffffff"
                          : compact ? "#1c292f"
                                    : "#22273a")},
        {"muted", QColor(light     ? "#525974"
                         : compact ? "#9cb6ba"
                                   : "#aeb6d1")},
        {"ink", QColor(light     ? "#192039"
                       : compact ? "#ddf4ef"
                                 : "#eff1ff")},
        {"line", QColor(light     ? "#ccd2e7"
                        : compact ? "#33444b"
                                  : "#363c55")},
        {"alert", QColor(light ? "#b32947" : "#ff92a7")},
    };
}
