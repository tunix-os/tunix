// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <QtWidgets/QtWidgets>
#include "terminal_keys.hpp"
#include "default_bindings.h"

/// Edit the effective bindings. Retain explicit custom actions and comments.
/// Serialize only differences from tvvt-wc's defaults, including explicit off.
class ShortcutEditor final : public QWidget {
    struct Binding {
        QString action, chord;
        int terminal = -1;
    };

    QList<Binding> rows;
    QMap<QString, QString> builtin;
    QByteArray saved;
    QStringList comments;
    const QString path = QStandardPaths::writableLocation(QStandardPaths::GenericConfigLocation) +
                         "/tvvt-wc/shortcuts.conf";
    QTreeWidget list;
    QLineEdit filter;
    QLabel hint;
    bool valid = true, dirty = false;

    static QString canonical(tvvt::Chord chord) {
        if (!chord.symbol)
            return {};
        // xkb_keysym_get_name returns one symbolic name or Uxxxxxxxx.
        char name[128];
        if (xkb_keysym_get_name(chord.symbol, name, sizeof(name)) <= 0)
            return {};
        QString result;
        if (chord.modifiers & tvvt::Super)
            result += "Super+";
        if (chord.modifiers & tvvt::Ctrl)
            result += "Ctrl+";
        if (chord.modifiers & tvvt::Shift)
            result += "Shift+";
        if (chord.modifiers & tvvt::Alt)
            result += "Alt+";
        if (chord.symbol == XKB_KEY_Page_Up)
            return result + "Page_Up";
        if (chord.symbol == XKB_KEY_Page_Down)
            return result + "Page_Down";
        return result + QString::fromLatin1(name);
    }

    static QString normalize(QString name) {
        return canonical(tvvt::Chord::parse(name.remove(' ').remove('\t').toLatin1().constData()));
    }

    void showRows() {
        list.clear();
        for (int i = 0; i < rows.size(); ++i) {
            const auto& row = rows[i];
            QString label = row.action;
            if (row.terminal < 0 && !label.startsWith("exec ")) {
                label.replace('-', ' ');
                label[0] = label.at(0).toUpper();
            }
            auto* item =
                new QTreeWidgetItem(&list, {label, row.chord.isEmpty() ? "Disabled" : row.chord,
                                            row.terminal < 0 ? "Desktop" : "Terminal"});
            item->setData(0, Qt::UserRole, i);
            item->setToolTip(0, row.action);
            item->setHidden(!label.contains(filter.text(), Qt::CaseInsensitive) &&
                            !row.chord.contains(filter.text(), Qt::CaseInsensitive));
            if (!list.currentItem() && !item->isHidden())
                list.setCurrentItem(item);
        }
    }

    void assign(QString text) {
        auto* item = list.currentItem();
        if (!item || item->isHidden())
            return;
        auto& row = rows[item->data(0, Qt::UserRole).toInt()];
        QString chord = normalize(text);
        if (!text.isEmpty() &&
            (chord.isEmpty() || chord == "Ctrl+Alt+BackSpace" || chord == "Ctrl+Alt+F12")) {
            hint.setText("Invalid or reserved shortcut.");
            return;
        }
        if (!chord.isEmpty()) {
            for (const auto& other : rows)
                if (&other != &row && other.chord == chord) {
                    hint.setText("Already used by " + other.action +
                                 ". Disable that shortcut first.");
                    return;
                }
        }
        dirty |= row.terminal < 0 && chord != row.chord;
        row.chord = chord;
        item->setText(1, chord.isEmpty() ? "Disabled" : chord);
        hint.setText("Apply to activate your changes.");
    }

    void edit() {
        if (!list.currentItem())
            return;
        QDialog dialog(this);
        dialog.setWindowTitle("Change shortcut");
        auto* layout = new QVBoxLayout(&dialog);
        layout->addWidget(
            new QLabel("Press a shortcut, or choose manual entry for keys used by the desktop."));

        class Recorder final : public QLineEdit {
            void keyPressEvent(QKeyEvent* event) override {
                if (!isReadOnly() || event->key() == Qt::Key_Escape ||
                    (event->key() == Qt::Key_Return && event->modifiers() == Qt::NoModifier)) {
                    QLineEdit::keyPressEvent(event);
                    return;
                }
                auto sym = xkb_keysym_to_lower(event->nativeVirtualKey());
                if (!sym || (sym >= XKB_KEY_Shift_L && sym <= XKB_KEY_Hyper_R))
                    return;
                const auto mods = event->modifiers();
                unsigned mask = 0;
                if (mods & Qt::ControlModifier)
                    mask |= tvvt::Ctrl;
                if (mods & Qt::ShiftModifier)
                    mask |= tvvt::Shift;
                if (mods & Qt::MetaModifier)
                    mask |= tvvt::Super;
                if (mods & Qt::AltModifier)
                    mask |= tvvt::Alt;
                setText(ShortcutEditor::canonical({mask, sym}));
                selectAll();
            }
        };

        auto* field = new Recorder;
        field->setText(rows[list.currentItem()->data(0, Qt::UserRole).toInt()].chord);
        field->setReadOnly(true);
        auto* manual = new QCheckBox("&Manual entry (XKB name, e.g. Super+e)");
        connect(manual, &QCheckBox::toggled, field, [field](bool checked) {
            field->setReadOnly(!checked);
            field->setFocus();
            field->selectAll();
        });
        field->selectAll();
        layout->addWidget(field);
        layout->addWidget(manual);
        auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
        connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
        connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
        layout->addWidget(buttons);
        if (dialog.exec())
            assign(field->text().trimmed());
    }

public:
    ShortcutEditor() {
        auto* layout = new QVBoxLayout(this);
        layout->setContentsMargins(0, 0, 0, 0);
        new QShortcut(QKeySequence::Find, this, [this] {
            filter.setFocus();
            filter.selectAll();
        });
        filter.setPlaceholderText("Filter actions or keys…");
        layout->addWidget(&filter);
        list.setRootIsDecorated(false);
        list.setAlternatingRowColors(true);
        list.setHeaderLabels({"Action", "Shortcut", "Scope"});
        list.header()->setStretchLastSection(false);
        list.header()->setSectionResizeMode(0, QHeaderView::Stretch);
        list.header()->setSectionResizeMode(1, QHeaderView::ResizeToContents);
        list.header()->setSectionResizeMode(2, QHeaderView::ResizeToContents);
        list.setMinimumHeight(280);
        layout->addWidget(&list, 1);
        auto* buttons = new QHBoxLayout;
        auto* change = new QPushButton("&Change…");
        auto* disable = new QPushButton("&Disable");
        buttons->addWidget(change);
        buttons->addWidget(disable);
        buttons->addStretch();
        layout->addLayout(buttons);
        hint.setTextFormat(Qt::PlainText);
        hint.setWordWrap(true);
        layout->addWidget(&hint);
        connect(&filter, &QLineEdit::textChanged, this, [this] { showRows(); });
        connect(&list, &QTreeWidget::itemActivated, this, [this] { edit(); });
        connect(change, &QPushButton::clicked, this, [this] { edit(); });
        connect(disable, &QPushButton::clicked, this, [this] { assign({}); });
    }

    void load(bool reset) {
        rows.clear();
        comments.clear();
        tvvt::Keys keys;
        keys.load();
        for (int i = 0; i < tvvt::NoAction; ++i) {
            const auto& action = tvvt::actions[i];
            rows.append(
                {action.label, reset ? normalize(action.chord) : canonical(keys.bindings[i]), i});
        }
        for (const auto& line : QString::fromLatin1(defaults).split('\n', Qt::SkipEmptyParts))
            builtin.insert(normalize(line.section('=', 0, 0)), line.section('=', 1).trimmed());
        auto effective = builtin;
        QFile file(path);
        valid = !file.exists() || file.open(QIODevice::ReadOnly);
        saved = file.isOpen() ? file.readAll() : QByteArray();
        dirty = reset;
        QSet<QString> seen;
        for (const auto& line : QString::fromUtf8(saved).split('\n')) {
            if (line.trimmed().isEmpty())
                continue;
            if (line.trimmed().startsWith('#')) {
                comments.append(line);
                continue;
            }
            const auto chord = normalize(line.section('=', 0, 0));
            const auto action = line.section('=', 1).trimmed();
            if (chord.isEmpty() || action.isEmpty() || seen.contains(chord))
                valid = false;
            seen.insert(chord);
            if (!reset)
                effective.insert(chord, action);
        }
        for (auto it = effective.cbegin(); it != effective.cend(); ++it)
            if (it.value() != "off")
                rows.append({it.value(), it.key()});
        const auto active = effective.values();
        const QSet<QString> assigned(active.begin(), active.end());
        for (const auto& action : builtin)
            if (!assigned.contains(action))
                rows.append({action, {}});
        showRows();
        hint.setText(valid ? "Double-click a shortcut to edit it."
                           : "Check shortcuts.conf before editing desktop keys.");
    }

    /// Stage and validate desktop bindings before replacing the file. Do not
    /// overwrite concurrent manual changes, even from another Settings window.
    bool save(QMap<QByteArray, QByteArray>& values) {
        QMap<QString, QString> changes;
        for (const auto& row : rows) {
            if (row.terminal >= 0)
                values[QByteArray("terminal.key.") + tvvt::actions[row.terminal].key] =
                    row.chord.isEmpty() ? QByteArray("off") : row.chord.toLatin1();
            else if (!row.chord.isEmpty())
                changes.insert(row.chord, row.action);
        }
        if (!dirty)
            return true;
        if (!valid || !QDir().mkpath(QFileInfo(path).absolutePath()))
            return false;
        for (auto it = builtin.cbegin(); it != builtin.cend(); ++it) {
            if (!changes.contains(it.key()))
                changes.insert(it.key(), "off");
            else if (changes.value(it.key()) == it.value())
                changes.remove(it.key());
        }
        QByteArray data;
        for (const auto& comment : comments)
            data += comment.toUtf8() + "\n";
        for (auto it = changes.cbegin(); it != changes.cend(); ++it)
            data += it.key().toUtf8() + " = " + it.value().toUtf8() + "\n";
        QTemporaryFile temp(path + ".XXXXXX");
        if (!temp.open() || temp.write(data) != data.size() || !temp.flush())
            return false;
        if (QProcess::execute("/usr/bin/tvvt-wc", {"--check-config", temp.fileName()}) != 0)
            return false;
        QFile current(path);
        if (current.exists() ? (!current.open(QIODevice::ReadOnly) || current.readAll() != saved)
                             : !saved.isEmpty())
            return false;
        QSaveFile target(path);
        if (!target.open(QIODevice::WriteOnly) || target.write(data) != data.size() ||
            !target.commit())
            return false;
        dirty = false;
        saved = data;
        return true;
    }
};
