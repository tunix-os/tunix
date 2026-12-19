// SPDX-License-Identifier: GPL-2.0-or-later
#include <QDir>
#include <QFileSystemWatcher>
#include <QResource>
#include <QSet>
#include <QSettings>
#include <QStandardPaths>
#include <QTimer>
#include <qpa/qplatformtheme.h>
#include <qpa/qplatformthemeplugin.h>
#include <qpa/qwindowsysteminterface.h>
#include <QIcon>
#include "appearance_config.h"
#include "widgettheme.hpp"

namespace {

/// Apply TVVT defaults without overriding explicit application fonts or palettes.
/// The plugin needs only QtGui, so it also works with Qt Quick applications.
class TunixTheme final : public QObject, public QPlatformTheme {
    Q_OBJECT
    const QString base_ = QStandardPaths::writableLocation(QStandardPaths::GenericConfigLocation);
    const QString panel_ = base_ + "/tvvt-shell/settings.ini";
    const QString desktop_ = base_ + "/tunix-desktop/appearance.conf";
    const bool icons_ = QResource::registerResource("/usr/share/tvvt/papirus.rcc");
    QPalette palette_;
    QFont ui_, fixed_;
    QString layout_, iconTheme_, cursorTheme_;
    QColor accent_;
    bool reduced_ = false;
    QFileSystemWatcher* watcher_ = nullptr;
    QTimer refresh_;

    void read() {
        const auto settings = appearance_get_themes();
        QSettings panel(panel_, QSettings::IniFormat);
        const QString layout = panel.value("layout", "vector").toString();
        QColor accent = QColor::fromRgb(settings.accent);
        QString icons = panel.value("iconTheme").toString();
        if (icons.isEmpty())
            icons = layout == "bloom" ? "Papirus" : "Papirus-Dark";
        const QString cursor = *settings.cursor_theme
                                   ? QString::fromUtf8(settings.cursor_theme)
                                   : qEnvironmentVariable("XCURSOR_THEME", "Vimix-cursors");
        if (iconTheme_ == icons && cursorTheme_ == cursor && layout_ == layout &&
            accent_ == accent && reduced_ == bool(settings.reduced_motion))
            return;

        const bool changedIcons = icons != iconTheme_;
        iconTheme_ = icons;
        cursorTheme_ = cursor;
        if (watcher_ && changedIcons)
            QIcon::setThemeName(icons);
        layout_ = layout;
        accent_ = accent;
        reduced_ = settings.reduced_motion;
        palette_ = desktopPalette(layout, accent);
        ui_ = desktopFont(layout);
        fixed_ = desktopFont(layout, true);
        if (watcher_)
            QWindowSystemInterface::handleThemeChange();
    }

    void watch() {
        // QSaveFile publishes by rename. Follow the nearest existing parent
        // even on first login, before either application directory exists.
        QSet<QString> next;
        for (const auto& file : {panel_, desktop_}) {
            QString parent = QFileInfo(file).absolutePath();
            while (!QDir(parent).exists()) {
                const auto up = QFileInfo(parent).absolutePath();
                if (up == parent)
                    break;
                parent = up;
            }
            next.insert(parent);
            if (QFileInfo::exists(file))
                next.insert(file);
        }
        for (const auto& path : watcher_->directories() + watcher_->files())
            if (!next.remove(path))
                watcher_->removePath(path);
        for (const auto& path : next)
            watcher_->addPath(path);
        read();
    }

public:
    TunixTheme() {
        read();
        // Qt constructs the platform theme before event dispatch is running.
        // Subscribe after startup, then sample again to close that race.
        QTimer::singleShot(0, this, [this] {
            watcher_ = new QFileSystemWatcher(this);
            refresh_.setSingleShot(true);
            auto changed = [this] { refresh_.start(0); };
            connect(watcher_, &QFileSystemWatcher::directoryChanged, this, changed);
            connect(watcher_, &QFileSystemWatcher::fileChanged, this, changed);
            connect(&refresh_, &QTimer::timeout, this, &TunixTheme::watch);
            watch();
            // A QFont created during platform initialization can cache the
            // font database fallback before Qt publishes this theme.
            QWindowSystemInterface::handleThemeChange();
        });
    }

    ~TunixTheme() override {
        if (icons_)
            QResource::unregisterResource("/usr/share/tvvt/papirus.rcc");
    }

    Qt::ColorScheme colorScheme() const override {
        return layout_ == "bloom" ? Qt::ColorScheme::Light : Qt::ColorScheme::Dark;
    }

    const QPalette* palette(Palette type) const override {
        return type == SystemPalette ? &palette_ : nullptr;
    }

    const QFont* font(Font type) const override {
        if (type == FixedFont)
            return &fixed_;
        return type == SystemFont ? &ui_ : nullptr;
    }

    QVariant themeHint(ThemeHint hint) const override {
        switch (hint) {
        case SystemIconThemeName:
            if (!icons_)
                return QStringLiteral("Adwaita");
            return iconTheme_;
        case SystemIconFallbackThemeName:
            return QStringLiteral("hicolor");
        case IconThemeSearchPaths: {
            QStringList paths{QDir::homePath() + "/.icons"};
            for (const auto& path :
                 QStandardPaths::standardLocations(QStandardPaths::GenericDataLocation))
                paths.append(path + "/icons");
            return paths;
        }
        case StyleNames:
            return QStringList{"Fusion"};
        case ShowDirectoriesFirst:
        case ShowIconsInMenus:
        case PreferFileIconFromTheme:
            return true;
        case MouseCursorTheme:
            return cursorTheme_;
        case MouseCursorSize: {
            int size = qEnvironmentVariableIntValue("XCURSOR_SIZE");
            return QSize(size > 0 ? size : 24, size > 0 ? size : 24);
        }
        case UiEffects:
            if (reduced_)
                return 0;
            break;
        default:
            break;
        }
        return QPlatformTheme::themeHint(hint);
    }
};

class TunixThemePlugin final : public QPlatformThemePlugin {
    Q_OBJECT
    Q_PLUGIN_METADATA(IID QPlatformThemeFactoryInterface_iid FILE "tunix.json")

public:
    QPlatformTheme* create(const QString& key, const QStringList&) override {
        return !key.compare("tunix", Qt::CaseInsensitive) ? new TunixTheme : nullptr;
    }
};

} // namespace

#include "theme.moc"
