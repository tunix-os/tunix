// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <QtGui/QFont>
#include <QtGui/QPalette>
#include <tunix/appearance_style.h>
#include "theme.hpp"

/// The platform theme and Appearance's unsaved preview use the same roles.
inline QPalette desktopPalette(const QString& layout, const QColor& accent) {
    const auto colors = shellColors(layout);
    auto color = [&](const char* key) { return colors.value(key).value<QColor>(); };
    QPalette palette(color("raised"));
    for (auto role :
         {QPalette::WindowText, QPalette::Text, QPalette::ButtonText, QPalette::ToolTipText}) {
        palette.setColor(role, color("ink"));
        palette.setColor(QPalette::Disabled, role, color("muted"));
    }
    palette.setColor(QPalette::Window, color("canvas"));
    for (auto role : {QPalette::Base, QPalette::Button, QPalette::ToolTipBase})
        palette.setColor(role, color("raised"));
    palette.setColor(QPalette::AlternateBase, color("canvas"));
    palette.setColor(QPalette::Mid, color("line"));
    palette.setColor(QPalette::PlaceholderText, color("muted"));
    palette.setColor(QPalette::Highlight, accent);
    palette.setColor(QPalette::Accent, accent);
    palette.setColor(QPalette::Link, accent);
    palette.setColor(QPalette::HighlightedText,
                     QColor::fromRgb(appearance_accent_ink(accent.rgb())));
    return palette;
}

/// Keep panel and widget type sizes in logical pixels. Qt applies the output scale.
inline QFont desktopFont(const QString& layout, bool fixed, const QString& family, int pixels) {
    const QString fallback = fixed || layout == "vector" ? "Fira Code" : "Inter Variable";
    QFont font(family.isEmpty() ? fallback : family);
    font.setPixelSize(pixels >= 8 && pixels <= 32 ? pixels : 14);
    return font;
}
