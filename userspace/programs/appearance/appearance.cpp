// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <QtWidgets/QtWidgets>
#include "tvvt_config.h"
#include "widgettheme.hpp"
#include "shortcuts.hpp"
#include "launcher_preferences.hpp"
#include "fonts.hpp"
#include "time_page.hpp"
#include "display_page.hpp"
#include "users_page.hpp"
#include "sound_page.hpp"

extern "C" bool notify_session(struct wl_display*, bool);
extern "C" bool usable_font(const char*, unsigned, int, int);

namespace {
bool notify(bool review = false) {
    auto* api = qApp->nativeInterface<QNativeInterface::QWaylandApplication>();
    return api && notify_session(api->display(), review);
}

// A failed write must leave the last readable configuration intact.
bool publish(const QString& path, const QByteArray& data) {
    QSaveFile file(path);
    return QDir().mkpath(QFileInfo(path).absolutePath()) && file.open(QIODevice::WriteOnly) &&
           file.setPermissions(QFile::ReadOwner | QFile::WriteOwner) &&
           file.write(data) == data.size() && file.commit();
}

class Color : public QPushButton {
public:
    QColor value;

    Color() {
        connect(this, &QPushButton::clicked, this, [this] {
            auto picked = QColorDialog::getColor(value, this, "Choose color",
                                                 QColorDialog::DontUseNativeDialog);
            if (picked.isValid())
                set(picked);
        });
    }

    void set(QColor color) {
        value = color;
        setText(color.name());
        QPixmap swatch(32, 16);
        swatch.fill(color);
        setIcon(swatch);
        setIconSize(swatch.size());
        if (changed)
            changed();
    }

    std::function<void()> changed;
};

class Settings : public QWidget {
    QStackedWidget tabs;
    QListWidget sidebar;
    QLabel heading;
    ShortcutEditor shortcuts;
    QComboBox icons, pointer;
    QComboBox layoutChoice, lock, login, waybar, decoration, frame, aa, cursor;
    QCheckBox big{"Big &terminal"}, shadows{"Window sha&dows"}, motion{"Reduce &motion"},
        bold{"Draw &bold glyphs"}, bright{"Show bold text &in bright colors"},
        blink{"Blink cursor"};
    Color accent, fg, bg;
    QComboBox indicator;
    QMap<QString, Color*> swatches;
    QVariantMap overrides;
    FontChoices typefaces;
    QLineEdit fontPath, hex;
    QSpinBox pixels, history;
    QLabel status, preview;
    const QString base = QStandardPaths::writableLocation(QStandardPaths::GenericConfigLocation);
    const QString panelPath = base + "/tvvt-wc/panel";
    QHash<QString, QCheckBox*> providers;
    QCheckBox remember{"Remember application launches"},
        forget{"Clear launch history when I apply"};
    QSettings shell{base + "/tvvt-shell/settings.ini", QSettings::IniFormat};
    QString savedPanel;
    size_t historyBytes = 0;
    uint32_t brightColor = 0;
    static constexpr size_t MiB = 1 << 20;

    QFormLayout* page(QString name) {
        auto* content = new QWidget;
        auto* form = new QFormLayout(content);
        form->setContentsMargins(22, 18, 22, 18);
        form->setVerticalSpacing(10);
        form->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
        auto* scroll = new QScrollArea;
        scroll->setWidgetResizable(true);
        scroll->setFrameShape(QFrame::NoFrame);
        scroll->setWidget(content);
        addCategory(name, scroll);
        return form;
    }

    void addCategory(const QString& name, QWidget* page) {
        static const QStringList symbols{"preferences-desktop-theme",
                                         "utilities-terminal",
                                         "system-search",
                                         "input-keyboard",
                                         "preferences-system-privacy",
                                         "video-display",
                                         "preferences-system-time",
                                         "system-users",
                                         "audio-card"};
        auto symbol = QIcon::fromTheme(symbols.at(tabs.count()),
                                       style()->standardIcon(QStyle::SP_ComputerIcon));
        auto* item = new QListWidgetItem(symbol, name, &sidebar);
        item->setSizeHint(QSize(0, 46));
        tabs.addWidget(page);
    }

    static void choice(QFormLayout* form, QString label, QComboBox& box, QStringList ids,
                       QStringList titles = {}) {
        for (int i = 0; i < ids.size(); ++i) {
            auto text = titles.value(i, ids[i]);
            text[0] = text[0].toUpper();
            box.addItem(text, ids[i]);
        }
        form->addRow(label, &box);
    }

    void updateTheme() {
        const auto name = layoutChoice.currentData().toString();
        const auto colors = resolvedColors(name, overrides);
        for (auto i = swatches.cbegin(); i != swatches.cend(); ++i) {
            const QSignalBlocker block(i.value());
            i.value()->set(colors.value(i.key()).value<QColor>());
        }
        auto color = [&](const char* key) { return colors.value(key).value<QColor>(); };
        const auto palette = desktopPalette(colors, accent.value);
        qApp->setProperty("tvvtSwitchIndicators", indicator.currentIndex() == 1);
        QApplication::setPalette(palette);
        const auto contrast = palette.highlightedText().color().name();
        setStyleSheet(
            QString(
                "QListWidget#categories {background:%2; border: none; border-right: 1px solid %1; padding:6px;}"
                "QListWidget#categories::item {padding:0 8px; border-left:3px solid transparent;}"
                "QListWidget#categories::item:hover {background:%3;}"
                "QListWidget#categories::item:selected {background:%3; color:%6; border-left-color:%4;}"
                "QLabel#heading {font-weight:600; font-size:21px; padding:14px 20px; border-bottom:1px solid %1;}"
                "QStackedWidget {border:none;}"
                "QPushButton, QLineEdit, QSpinBox, QComboBox {min-height: 26px;} "
                "QPushButton:default:enabled {background: %4; color: %5; border: none; border-radius: 4px;} "
                "QPushButton:default:enabled:pressed {background: %3; color: %6;}")
                .arg(color("line").name(), color("canvas").name(), color("raised").name(),
                     accent.value.name(), contrast, color("ink").name()));
        typefaces.preview(name);
        QApplication::setFont(typefaces.interfaceFont(name));
        sidebar.setFixedWidth(sidebar.fontMetrics().horizontalAdvance("User Management") + 90);
    }

    void updatePreview() {
        QFont font = typefaces.terminalFont();
        font.setPixelSize(qMin(32, pixels.value()));
        preview.setFont(font);
        preview.setStyleSheet(QString("padding: 12px; background: %1; color: %2")
                                  .arg(bg.value.name(), fg.value.name()));
        preview.setText(
            QString("tunix ~ $ <span style='color:%1;font-weight:%2'>Hello, world!</span>")
                .arg(bright.isChecked() ? QColor::fromRgb(brightColor).name() : fg.value.name(),
                     bold.isChecked() ? "bold" : "normal"));
    }

    void launcherPage() {
        auto* launcher = page("Launcher");
        launcher->addRow(new QLabel("Choose what Super+Space can search."));
        auto provider = [&](QString key, QString name, QString example) {
            auto* toggle = new QCheckBox(name);
            providers.insert(key, toggle);
            launcher->addRow(toggle, new QLabel(example));
        };
        provider("applications", "Applications", "Files, Terminal, TVVT Settings");
        provider("windows", "Open windows", "@title");
        provider("commands", "Shell &commands", ">htop");
        provider("calculator", "Calculator", "=1920/16");
        provider("files", "Files and folders", "~/Documents/");
        provider("settings", "Settings pages", "Theme, fonts, sharing");
        provider("workspaces", "Workspaces", "Workspace 2");
        provider("power", "Session controls", "Lock, log out, reboot, power off");
        launcher->addRow(&remember);
        launcher->addRow(&forget);
        auto* note = new QLabel("Clearing history keeps your pins. The launcher never saves "
                                "search text, commands or paths.");
        note->setWordWrap(true);
        launcher->addRow(note);
    }

    bool saveLauncher() {
        QSettings options(tunix::search::configPath(), QSettings::IniFormat);
        for (auto it = providers.cbegin(); it != providers.cend(); ++it)
            options.setValue("Providers/" + it.key(), it.value()->isChecked());
        options.setValue("History/Remember", remember.isChecked());
        options.sync();
        if (options.status() != QSettings::NoError)
            return false;
        if (forget.isChecked() || !remember.isChecked()) {
            tunix::search::Preferences prefs;
            prefs.load();
            prefs.recent.clear();
            if (!prefs.save())
                return false;
            forget.setChecked(false);
        }
        return true;
    }

    void load(bool defaults) {
        tvvt_config t{};
        if (defaults)
            tvvt_defaults(&t);
        else
            tvvt_load(&t);
        auto a = defaults ? appearance_defaults() : appearance_get_themes();
        auto select = [](QComboBox& box, QString id) {
            box.setCurrentIndex(qMax(0, box.findData(id)));
        };
        select(layoutChoice, defaults ? "vector" : shell.value("layout", "vector").toString());
        overrides = defaults ? QVariantMap{} : colorOverrides(shell);
        indicator.setCurrentIndex(!defaults && shell.value("switchIndicators").toBool() ? 1 : 0);
        typefaces.load(shell, defaults);
        select(lock, defaults ? "night" : shell.value("greeter", "night").toString());
        select(icons, defaults ? "" : shell.value("iconTheme").toString());
        select(pointer, QString::fromUtf8(a.cursor_theme));
        shortcuts.load(defaults);
        select(login, defaults ? "default" : savedPanel);
        tunix::search::Preferences prefs;
        if (!defaults)
            prefs.load();
        for (auto it = providers.cbegin(); it != providers.cend(); ++it)
            it.value()->setChecked(prefs.enabled(it.key()));
        remember.setChecked(prefs.remember);
        forget.setChecked(false);
        waybar.setCurrentIndex(a.panel);
        decoration.setCurrentIndex(a.frame);
        frame.setCurrentIndex(a.style);
        big.setChecked(a.big_terminal);
        shadows.setChecked(a.shadows);
        motion.setChecked(a.reduced_motion);
        accent.set(QColor::fromRgb(a.accent));
        hex.setText(accent.value.name());
        aa.setCurrentIndex(t.antialias);
        cursor.setCurrentIndex(t.cursor);
        blink.setChecked(t.blink);
        fontPath.setText(QString::fromUtf8(t.font));
        typefaces.selectFile(fontPath.text());
        pixels.setValue(t.pixels);
        brightColor = t.colors[15];
        fg.set(QColor::fromRgb(t.colors[7]));
        bg.set(QColor::fromRgb(t.colors[0]));
        bold.setChecked(t.bold);
        bright.setChecked(t.bold_bright);
        history.setValue(qMin(size_t(INT_MAX), t.history_bytes / MiB));
        historyBytes = t.history_bytes;
        updatePreview();
    }

    void setTerminalFont(const QString& path) {
        fontPath.setText(path);
        typefaces.selectFile(path);
        updatePreview();
    }

    void apply() {
        if (hex.text().toLower() != accent.value.name()) {
            status.setText("Enter a color in #RRGGBB form.");
            return;
        }
        const auto path = fontPath.text().toUtf8();
        auto area = screen()->availableSize();
        if (path.contains('\0') || !QFileInfo(fontPath.text()).isFile() ||
            !usable_font(path.constData(), pixels.value(), area.width(), area.height())) {
            tabs.setCurrentIndex(1);
            fontPath.setFocus();
            status.setText("Choose a readable font at a supported size.");
            return;
        }
        char file[PATH_MAX];
        if (!appearance_path(file, sizeof(file))) {
            status.setText("Cannot locate configuration.");
            return;
        }
        // Round-trip keys owned by newer clients and user palette overrides.
        using Values = QMap<QByteArray, QByteArray>;
        Values values;
        appearance_read(
            file, "",
            [](void* data, const char* k, const char* v) {
                static_cast<Values*>(data)->insert(k, v);
            },
            &values);
        auto id = [](QComboBox& box) { return box.currentData().toByteArray(); };
        if (!shortcuts.save(values)) {
            tabs.setCurrentIndex(3);
            status.setText(
                "Cannot apply shortcuts. Check shortcuts.conf for conflicts or external edits.");
            return;
        }
        values["cursor_theme"] = id(pointer);
        values["waybar"] = id(waybar);
        values["decorations"] = id(decoration);
        values["frame_style"] = id(frame);
        values["accent"] = accent.value.name().toLatin1();
        values["shadows"] = shadows.isChecked() ? "on" : "off";
        values["reduced_motion"] = motion.isChecked() ? "on" : "off";
        values["big_terminal"] = big.isChecked() ? "on" : "off";
        values["terminal.font"] = path;
        values["terminal.pixels"] = QByteArray::number(pixels.value());
        values["terminal.history_bytes"] = QByteArray::number(qulonglong(historyBytes));
        values["terminal.antialias"] = id(aa);
        values["terminal.cursor"] = id(cursor);
        values["terminal.bold"] = bold.isChecked() ? "1" : "0";
        values["terminal.bold_bright"] = bright.isChecked() ? "1" : "0";
        values["terminal.blink"] = blink.isChecked() ? "1" : "0";
        values.remove("terminal.color0");
        values.remove("terminal.color7");
        values["terminal.background"] = bg.value.name().toLatin1();
        values["terminal.foreground"] = fg.value.name().toLatin1();
        QByteArray text;
        for (auto i = values.cbegin(); i != values.cend(); ++i)
            text += i.key() + "=" + i.value() + "\n";
        if (!publish(QString::fromUtf8(file), text)) {
            status.setText("Cannot save appearance.");
            return;
        }
        shell.setValue("layout", layoutChoice.currentData());
        shell.setValue("greeter", lock.currentData());
        shell.setValue("iconTheme", icons.currentData());
        shell.setValue("cursorTheme", pointer.currentData());
        typefaces.save(shell);
        // Export plain RGB roles for GTK without loading Qt in GTK processes.
        shell.setValue("switchIndicators", indicator.currentIndex() == 1);
        shell.remove("CustomPalette");
        for (auto i = overrides.cbegin(); i != overrides.cend(); ++i)
            shell.setValue("CustomPalette/" + i.key(), i.value().value<QColor>().name());
        const auto colors = resolvedColors(layoutChoice.currentData().toString(), overrides);
        for (auto it = colors.cbegin(); it != colors.cend(); ++it)
            shell.setValue("Palette/" + it.key(), it.value().value<QColor>().name().mid(1));
        shell.sync();
        const bool savedLauncher = saveLauncher();
        updateTheme();
        const auto panel = login.currentData().toString();
        bool ok = true;
        if (panel != savedPanel) {
            ok = panel == "default" ? (!QFile::exists(panelPath) || QFile::remove(panelPath))
                                    : publish(panelPath, panel.toUtf8() + "\n");
            if (ok)
                savedPanel = panel;
        }
        bool active = notify();
        status.setText(!savedLauncher ? "Could not save launcher preferences."
                       : !ok          ? "Could not save login panel."
                       : shell.status() != QSettings::NoError ? "Could not save shell settings."
                       : active ? "Saved. Panel selection applies at login."
                                : "Saved for the next login.");
    }

public:
    void selectPage(int index) {
        tabs.setCurrentIndex(index);
    }

    Settings() {
        setWindowTitle("TVVT Settings");
        QFile panel(panelPath);
        savedPanel = panel.open(QIODevice::ReadOnly) ? QString::fromUtf8(panel.readLine()).trimmed()
                                                     : "default";
        auto* main = new QVBoxLayout(this);
        main->setContentsMargins(16, 16, 16, 16);
        main->setSpacing(14);
        auto* body = new QHBoxLayout;
        main->addLayout(body, 1);
        sidebar.setObjectName("categories");
        sidebar.setIconSize(QSize(24, 24));
        sidebar.setFixedWidth(fontMetrics().horizontalAdvance("User Management") + 90);
        sidebar.setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
        body->addWidget(&sidebar);
        auto* detail = new QVBoxLayout;
        detail->setSpacing(0);
        body->addLayout(detail, 1);
        heading.setObjectName("heading");
        detail->addWidget(&heading);
        detail->addWidget(&tabs, 1);
        connect(&sidebar, &QListWidget::currentRowChanged, &tabs, &QStackedWidget::setCurrentIndex);
        connect(&tabs, &QStackedWidget::currentChanged, this, [this](int index) {
            if (index >= 0) {
                sidebar.setCurrentRow(index);
                heading.setText(sidebar.item(index)->text());
            }
        });
        auto* desktop = page("Appearance");
        auto section = [](QFormLayout* form, const QString& name) {
            auto* label = new QLabel(name);
            QFont title = label->font();
            title.setBold(true);
            label->setFont(title);
            form->addRow(label);
        };
        section(desktop, "Colors and themes");
        choice(desktop, "Shell t&heme", layoutChoice, {"vector", "orbit", "bloom"});
        auto* edit = new QPushButton("Edit panels and widgets…");
        edit->setToolTip("Customize the running Quickshell desktop");
        connect(edit, &QPushButton::clicked, this, [this, edit] {
            auto* command = new QProcess(this);
            edit->setEnabled(false);
            auto finish = [this, edit, command](bool ok) {
                if (!ok)
                    status.setText("Open a TVVT Quickshell session to edit panels.");
                edit->setEnabled(true);
                command->deleteLater();
            };
            connect(command, &QProcess::finished, this,
                    [finish](int code, QProcess::ExitStatus state) {
                        finish(!code && state == QProcess::NormalExit);
                    });
            connect(command, &QProcess::errorOccurred, this, [finish](auto error) {
                if (error == QProcess::FailedToStart)
                    finish(false);
            });
            command->start("/usr/bin/tvvt-shell", {"--edit"});
        });
        desktop->addRow("Desktop layout", edit);
        choice(desktop, "Loc&k screen", lock, {"night", "light", "console"});
        auto* colors = new QHBoxLayout;
        colors->addWidget(&hex);
        colors->addWidget(&accent);
        auto* accentLabel = new QLabel("A&ccent color");
        accentLabel->setBuddy(&hex);
        desktop->addRow(accentLabel, colors);
        hex.setMaxLength(7);
        connect(&hex, &QLineEdit::textEdited, this, [this](const QString& value) {
            uint32_t rgb;
            if (appearance_rgb(value.toLatin1().constData(), &rgb))
                accent.set(QColor::fromRgb(rgb));
        });
        choice(desktop, "&Icon set", icons, {"", "Papirus", "Papirus-Dark", "Adwaita"},
               {"Follow shell", "Papirus", "Papirus Dark", "Adwaita"});
        choice(desktop, "M&ouse pointer", pointer, {"Vimix-cursors", "Vimix-white-cursors"},
               {"Vimix Dark", "Vimix Light"});
        // Discover icon and Xcursor themes without exposing hicolor as a style.
        QStringList roots{QDir::homePath() + "/.icons"};
        for (const auto& path :
             QStandardPaths::standardLocations(QStandardPaths::GenericDataLocation))
            roots.append(path + "/icons");
        for (const auto& root : roots) {
            QDir dir(root);
            for (const auto& id : dir.entryList(QDir::Dirs | QDir::NoDotAndDotDot, QDir::Name)) {
                if (id == "hicolor" || id == "default" || id != id.trimmed() || id.contains('\n') ||
                    id.contains('\r'))
                    continue;
                QDir theme(dir.filePath(id));
                if (theme.exists("cursors/left_ptr") && pointer.findData(id) < 0)
                    pointer.addItem(id, id);
                if (icons.findData(id) < 0 && theme.exists("index.theme")) {
                    QSettings index(theme.filePath("index.theme"), QSettings::IniFormat);
                    if (index.contains("Icon Theme/Directories"))
                        icons.addItem(id, id);
                }
            }
        }
        section(desktop, "Fonts");
        typefaces.populate(desktop);
        section(desktop, "Windows and effects");
        choice(desktop, "&Frame style", frame, {"classic", "trace", "vector"});
        QStringList themes = {"default", "midnight", "light", "forest"};
        choice(desktop, "Window &palette", decoration, themes);
        desktop->addRow(&shadows);
        desktop->addRow(&motion);
        section(desktop, "Application colors and controls");
        choice(desktop, "Binar&y controls", indicator, {"check", "switch"},
               {"Checkboxes", "Switches"});
        const QPair<QString, QString> roles[] = {{"canvas", "Window background"},
                                                 {"raised", "Fields and buttons"},
                                                 {"ink", "Text"},
                                                 {"muted", "Secondary text"},
                                                 {"line", "Borders"},
                                                 {"alert", "Alerts"}};
        for (const auto& [role, title] : roles) {
            auto* picker = new Color;
            swatches.insert(role, picker);
            picker->changed = [this, key = role, picker] {
                if (picker->signalsBlocked())
                    return;
                overrides.insert(key, picker->value);
                updateTheme();
            };
            auto* row = new QHBoxLayout;
            row->addWidget(picker);
            auto* clear = new QPushButton("Follow theme");
            connect(clear, &QPushButton::clicked, this, [this, key = role] {
                overrides.remove(key);
                updateTheme();
            });
            row->addWidget(clear);
            desktop->addRow(title, row);
        }
        connect(&indicator, &QComboBox::currentIndexChanged, this, &Settings::updateTheme);
        section(desktop, "Panel");
        choice(desktop, "&Waybar colors", waybar, themes);
        QStringList panels = {"default"};
        for (auto name : {"quickshell", "waybar"})
            if (QFileInfo(QString("/usr/bin/") + name).isExecutable())
                panels << name;
        panels << "none";
        choice(desktop, "Panel at &login", login, panels);

        auto* terminal = page("Big Terminal");
        terminal->addRow("Typefa&ce", &typefaces.terminal);
        connect(&typefaces.terminal, &QComboBox::activated, this, [this](int index) {
            // Home and the arrow keys also activate entries. Keep keyboard
            // focus in the list when traversing the Custom file entry.
            if (index > 0)
                setTerminalFont(typefaces.terminal.currentData().toString());
        });
        connect(&fontPath, &QLineEdit::editingFinished, this, [this] {
            typefaces.selectFile(fontPath.text());
            updatePreview();
        });
        auto* fonts = new QHBoxLayout;
        fonts->addWidget(&fontPath);
        auto* browse = new QPushButton("Browse…");
        fonts->addWidget(browse);
        connect(browse, &QPushButton::clicked, this, [this] {
            auto path = QFileDialog::getOpenFileName(this, "Choose terminal font", fontPath.text(),
                                                     "Fonts (*.ttf *.otf *.ttc)", nullptr,
                                                     QFileDialog::DontUseNativeDialog);
            if (!path.isEmpty())
                setTerminalFont(path);
        });
        terminal->addRow("Font file", fonts);
        pixels.setRange(4, USHRT_MAX);
        terminal->addRow("Font &size (px)", &pixels);
        terminal->addRow("Foreground", &fg);
        terminal->addRow("Background", &bg);
        choice(terminal, "Antialiasin&g", aa, {"gray", "mono", "rgb", "bgr"},
               {"Grayscale", "Off", "Subpixel RGB", "Subpixel BGR"});
        choice(terminal, "Cursor", cursor, {"underline", "block", "bar"});
        history.setRange(0, INT_MAX);
        terminal->addRow("Sc&rollback (MiB)", &history);
        terminal->addRow(&big);
        terminal->addRow(&bold);
        terminal->addRow(&bright);
        terminal->addRow(&blink);
        terminal->addRow(&preview);
        launcherPage();
        auto* keys = page("Shortcuts");
        keys->addRow(&shortcuts);
        auto* sharing = page("Sharing");
        auto* review = new QPushButton("Re&view screen sharing");
        sharing->addRow(new QLabel("Review or revoke active captures in the compositor."));
        sharing->addRow(review);
        connect(review, &QPushButton::clicked, this, [this] {
            if (!notify(true))
                status.setText("Sharing review unavailable.");
        });
        const int firstProtected = tabs.count();
        addCategory("Display", displayPage());
        auto* system = page("Date & Time");
        system->addRow(new TimePage([] { notify(); }));
        page("User Management")->addRow(new UsersPage());
        page("Sound")->addRow(new SoundPage());
        // Applying machine settings must never save unrelated personal edits.
        auto* personal = new QWidget(this);
        auto* actions = new QHBoxLayout(personal);
        actions->setContentsMargins(0, 0, 0, 0);
        main->addWidget(personal);
        connect(&tabs, &QStackedWidget::currentChanged, personal,
                [personal, firstProtected](int i) { personal->setVisible(i < firstProtected); });
        auto* reset = new QPushButton("Defaults");
        auto* save = new QPushButton("&Apply");
        save->setDefault(true);
        save->setMinimumWidth(100);
        reset->setMinimumWidth(100);
        status.setWordWrap(true);
        actions->addWidget(reset);
        actions->addWidget(&status, 1);
        actions->addWidget(save);
        connect(reset, &QPushButton::clicked, this, [this] {
            load(true);
            status.setText("Apply to restore defaults.");
        });
        connect(save, &QPushButton::clicked, this, &Settings::apply);
        connect(&history, &QSpinBox::valueChanged, this,
                [this](int n) { historyBytes = size_t(n) * MiB; });
        load(false);
        accent.changed = [this] {
            hex.setText(accent.value.name());
            updateTheme();
        };
        fg.changed = bg.changed = [this] { updatePreview(); };
        connect(&layoutChoice, &QComboBox::currentIndexChanged, this, &Settings::updateTheme);
        connect(&pixels, &QSpinBox::valueChanged, this, &Settings::updatePreview);
        for (auto* box : {&bold, &bright})
            connect(box, &QCheckBox::toggled, this, &Settings::updatePreview);
        new QShortcut(QKeySequence::Close, this, [this] { close(); });
        for (int step : {-1, 1})
            new QShortcut(QKeySequence(step < 0 ? "Ctrl+PgUp" : "Ctrl+PgDown"), this, [this, step] {
                tabs.setCurrentIndex((tabs.currentIndex() + step + tabs.count()) % tabs.count());
            });
        updateTheme();
        resize(QSize(970, 735).boundedTo(screen()->availableSize()));
    }
};
}

int main(int argc, char** argv) {
    QApplication app(argc, argv);
    QApplication::setStyle("TVVT");
    QApplication::setDesktopFileName("tunix-appearance");
    Settings window;
    const auto args = app.arguments();
    if (args.size() != 1) {
        const QStringList pages{"desktop", "terminal", "launcher", "shortcuts", "sharing",
                                "display", "datetime", "users",    "sound"};
        const int page = pages.indexOf(args.value(2));
        if (args.size() != 3 || args[1] != "--page" || page < 0) {
            fputs(
                "usage: tvvt-settings [--page desktop|terminal|launcher|shortcuts|sharing|display|datetime|users|sound]\n",
                stderr);
            return 1;
        }
        window.selectPage(page);
    }
    window.show();
    return app.exec();
}
