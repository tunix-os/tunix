// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "fonts.hpp"
#include "widgettheme.hpp"
#include <QDir>
#include <QFileInfo>
#include <QFontDatabase>
#include <QFormLayout>
#include <QSettings>
#include <fontconfig/fontconfig.h>

namespace {
void row(QFormLayout* form, const QString& text, QComboBox& box, QSpinBox& pixels) {
    auto* fields = new QHBoxLayout;
    auto* label = new QLabel(text);
    label->setBuddy(&box);
    box.setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
    box.setMinimumContentsLength(14);
    fields->addWidget(&box, 1);
    pixels.setRange(8, 32);
    pixels.setSuffix(" px");
    fields->addWidget(&pixels);
    form->addRow(label, fields);
}

// Qt's font engine already shares Fontconfig's current installation. Ask
// Fontconfig once for the face and file metadata Qt's family list omits.
void installed(QComboBox& ui, QComboBox& mono, QComboBox& terminal) {
    ui.addItem("Follow shell", "");
    mono.addItem("System default", "");
    terminal.addItem("Custom file", "");
    FcPattern* query = FcPatternCreate();
    FcObjectSet* fields = FcObjectSetBuild(FC_FAMILY, FC_STYLE, FC_FILE, FC_INDEX, FC_SPACING,
                                           FC_SCALABLE, FC_CHARSET, nullptr);
    FcFontSet* faces = query && fields ? FcFontList(nullptr, query, fields) : nullptr;
    QMap<QString, bool> families;
    QMultiMap<QString, QPair<QString, QFont>> files;
    if (faces) {
        for (int i = 0; i < faces->nfont; ++i) {
            const auto* face = faces->fonts[i];
            FcChar8 *name, *file, *style;
            FcCharSet* chars;
            FcBool scalable;
            int spacing = 0, index = 0;
            if (FcPatternGetString(face, FC_FAMILY, 0, &name) != FcResultMatch ||
                FcPatternGetBool(face, FC_SCALABLE, 0, &scalable) != FcResultMatch || !scalable ||
                FcPatternGetCharSet(face, FC_CHARSET, 0, &chars) != FcResultMatch ||
                !FcCharSetHasChar(chars, 'A') || !FcCharSetHasChar(chars, '0'))
                continue; // Skip emoji-only and symbol fonts as primary faces.
            const auto family = QString::fromUtf8(reinterpret_cast<const char*>(name));
            FcPatternGetInteger(face, FC_SPACING, 0, &spacing);
            const bool fixed = spacing == FC_MONO || spacing == FC_CHARCELL;
            families[family] |= fixed;
            FcPatternGetInteger(face, FC_INDEX, 0, &index);
            if (!fixed || index || FcPatternGetString(face, FC_FILE, 0, &file) != FcResultMatch)
                continue;
            auto path = QString::fromUtf8(reinterpret_cast<const char*>(file));
            QFont font(family);
            QString label = family;
            if (FcPatternGetString(face, FC_STYLE, 0, &style) == FcResultMatch) {
                const auto variant = QString::fromUtf8(reinterpret_cast<const char*>(style));
                font.setStyleName(variant);
                if (variant != "Regular" && variant != "Book")
                    label += " " + variant;
            }
            files.insert(label, {path, font});
        }
        FcFontSetDestroy(faces);
    }
    if (fields)
        FcObjectSetDestroy(fields);
    if (query)
        FcPatternDestroy(query);

    for (auto it = families.cbegin(); it != families.cend(); ++it) {
        for (auto* box : {&ui, &mono}) {
            if (box == &mono && !it.value())
                continue;
            box->addItem(it.key(), it.key());
            box->setItemData(box->count() - 1, QFont(it.key()), Qt::FontRole);
        }
    }
    for (auto it = files.cbegin(); it != files.cend(); ++it) {
        terminal.addItem(it.key(), it.value().first);
        terminal.setItemData(terminal.count() - 1, it.value().second, Qt::FontRole);
        terminal.setItemData(terminal.count() - 1, it.value().first, Qt::ToolTipRole);
    }
}
} // namespace

void FontChoices::populate(QFormLayout* form) {
    installed(family, fixed, terminal);
    row(form, "&UI font", family, size);
    row(form, "Mo&nospace", fixed, fixedSize);
    auto* samples = new QVBoxLayout;
    sample.setText("The quick brown fox jumps over the lazy dog.");
    code.setText("0123456789   []{}   il1  O0   @tunix");
    for (auto* line : {&sample, &code}) {
        line->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
        samples->addWidget(line);
    }
    form->addRow("Preview", samples);
    auto refresh = [this] { preview(layoutName); };
    for (auto* box : {&family, &fixed})
        QObject::connect(box, &QComboBox::currentIndexChanged, &sample, refresh);
    for (auto* pixels : {&size, &fixedSize})
        QObject::connect(pixels, &QSpinBox::valueChanged, &sample, refresh);
}

void FontChoices::load(const QSettings& settings, bool defaults) {
    auto restore = [&](QComboBox& box, QSpinBox& pixels, const QString& prefix) {
        const auto face = defaults ? QString() : settings.value(prefix + "Family").toString();
        // Keep a preference for an uninstalled font when saving other settings.
        if (box.findData(face) < 0)
            box.addItem(face + " (unavailable)", face);
        box.setCurrentIndex(box.findData(face));
        const int value = defaults ? 14 : settings.value(prefix + "Pixels", 14).toInt();
        pixels.setValue(value >= pixels.minimum() && value <= pixels.maximum() ? value : 14);
    };
    restore(family, size, "font");
    restore(fixed, fixedSize, "fixed");
}

void FontChoices::save(QSettings& settings) const {
    settings.setValue("fontFamily", family.currentData());
    settings.setValue("fontPixels", size.value());
    settings.setValue("fixedFamily", fixed.currentData());
    settings.setValue("fixedPixels", fixedSize.value());
}

QFont FontChoices::interfaceFont(const QString& layout) const {
    return desktopFont(layout, false, family.currentData().toString(), size.value());
}

void FontChoices::preview(const QString& layout) {
    layoutName = layout;
    sample.setFont(interfaceFont(layout));
    code.setFont(desktopFont(layout, true, fixed.currentData().toString(), fixedSize.value()));
}

FontChoices::~FontChoices() {
    if (customId >= 0)
        QFontDatabase::removeApplicationFont(customId);
}

void FontChoices::selectFile(const QString& path) {
    // Loading a custom file can rebuild Qt's font database. Do it only
    // after completing an edit, never as each character of the path arrives.
    if (customId >= 0) {
        QFontDatabase::removeApplicationFont(customId);
        customId = -1;
    }
    const int face = terminal.findData(path);
    terminal.setCurrentIndex(qMax(0, face));
    if (face < 0 && QDir::isAbsolutePath(path) && QFileInfo(path).isFile())
        customId = QFontDatabase::addApplicationFont(path);
}

QFont FontChoices::terminalFont() const {
    if (terminal.currentIndex() > 0)
        return terminal.currentData(Qt::FontRole).value<QFont>();
    if (customId >= 0) {
        const auto faces = QFontDatabase::applicationFontFamilies(customId);
        if (!faces.isEmpty())
            return QFont(faces.first());
    }
    return QFontDatabase::systemFont(QFontDatabase::FixedFont);
}
