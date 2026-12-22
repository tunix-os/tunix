// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <QComboBox>
#include <QLabel>
#include <QSpinBox>

class QFormLayout;
class QSettings;

/// Family names select toolkit fonts. The terminal instead needs an exact
/// file because it opens face zero with FreeType outside Qt.
class FontChoices {
    QComboBox family, fixed;
    QSpinBox size, fixedSize;
    QLabel sample, code;
    QString layoutName;
    int customId = -1;

public:
    ~FontChoices();
    QComboBox terminal;
    void populate(QFormLayout* form);
    void load(const QSettings& settings, bool defaults);
    void save(QSettings& settings) const;
    void preview(const QString& layout);
    QFont interfaceFont(const QString& layout) const;
    void selectFile(const QString& path);
    QFont terminalFont() const;
};
