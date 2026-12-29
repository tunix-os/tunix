// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "results.hpp"
#include "calculate.hpp"
#include "match.hpp"

#include <QDir>

namespace tunix::search {
namespace {
QString expand(const QString& text) {
    if (text == "~" || text.startsWith("~/"))
        return QDir::homePath() + (text.size() == 1 ? "/" : text.mid(1));
    if (text.startsWith("./") || text.startsWith("../"))
        return QDir::homePath() + "/" + text;
    return text.startsWith('/') ? text : QString();
}

void settings(QList<Entry>& entries) {
    entries.emplaceBack(
        Kind::Setting, "Desktop appearance", "Panel, accent, frames and lock screen",
        "preferences-desktop-theme", "desktop",
        "theme fonts typography icons cursor wallpaper border decoration vector trace night");
    entries.emplaceBack(Kind::Setting, "Big Terminal", "Fonts, colors, cursor and scrollback",
                        "preferences-desktop-font", "terminal",
                        "terminal appearance font antialiasing");
    entries.emplaceBack(Kind::Setting, "Launcher", "Search providers and history", "system-search",
                        "launcher", "search providers suggestions history");
    entries.emplaceBack(Kind::Setting, "Keyboard shortcuts", "Desktop and terminal bindings",
                        "input-keyboard", "shortcuts", "hotkeys key bindings copy paste scroll");
    entries.emplaceBack(Kind::Setting, "Screen sharing", "Review capture permissions",
                        "preferences-system-privacy", "sharing", "screenshot capture privacy");
    entries.emplaceBack(Kind::Setting, "Date & Time", "Time zone, clock format and network time",
                        "preferences-system-time", "datetime",
                        "timezone clock sync ntp sntp 12h 24h");
    entries.emplaceBack(Kind::Setting, "User Management", "Local accounts and administrators",
                        "system-users", "users", "password sudo login useradd admin");
    entries.emplaceBack(Kind::Setting, "Sound", "Playback and recording devices", "audio-card",
                        "sound", "audio microphone speakers mixer volume mute input output");
}

void power(QList<Entry>& entries) {
    entries.emplaceBack(Kind::Power, "Lock screen", "Protect this session", "system-lock-screen",
                        "lock");
    entries.emplaceBack(Kind::Power, "Log out", "End this desktop session", "system-log-out",
                        "logout", "logout sign out");
    entries.emplaceBack(Kind::Power, "Reboot", "Restart the computer", "system-reboot", "reboot",
                        "power restart");
    entries.emplaceBack(Kind::Power, "Power off", "Shut down the computer", "system-shutdown",
                        "shutdown", "poweroff shutdown");
}

} // namespace

QString parentPath(const QString& text) {
    QString path = expand(text);
    return path.left(path.lastIndexOf('/') + 1);
}

Results search(const Query& query) {
    Results result;
    const auto& prefs = query.preferences;
    const auto& text = query.text;
    auto single = [&](Entry entry) {
        result.extra.append(std::move(entry));
        result.hits.append({0, 0, true});
    };
    auto disabled = [&](const QString& provider) {
        if (prefs.enabled(provider))
            return false;
        result.message = "This provider is disabled in TVVT Settings → Launcher";
        return true;
    };

    if (text.startsWith('=')) {
        if (!disabled("calculator")) {
            QString value = calculate(QStringView(text).mid(1));
            if (value.isEmpty())
                result.message = "Enter an expression, for example =1920/16";
            else
                single({Kind::Calculator, value, "Copy result", "accessories-calculator", value});
        }
        return result;
    }
    if (text.startsWith('>')) {
        if (!disabled("commands")) {
            const QString command = text.mid(1).trimmed();
            if (command.isEmpty())
                result.message = "Type a command to run in a terminal";
            else if (!command.contains(QChar::Null))
                single({Kind::Command, command, "Run in Terminal", "utilities-terminal", command});
        }
        return result;
    }

    const auto path = parentPath(text);
    const bool files = !path.isEmpty();
    const bool windows = text.startsWith('@');
    if (files) {
        if (disabled("files"))
            return result;
        if (!query.catalog || query.catalog->location != path) {
            result.message = "Reading folder…";
            return result;
        }
        if (!query.catalog->error.isEmpty()) {
            result.message = query.catalog->error;
            return result;
        }
        result.catalog = query.catalog;
        result.needle = expand(text).mid(path.size()).toCaseFolded();
        if (result.needle.isEmpty())
            result.extra.emplaceBack(Kind::Folder, path, "Open this folder", "folder-open", path);
    } else if (windows) {
        if (disabled("windows"))
            return result;
        result.needle = text.mid(1).trimmed().toCaseFolded();
        result.extra = query.windows;
    } else {
        result.needle = text.trimmed().toCaseFolded();
        if (prefs.enabled("applications"))
            result.catalog = query.catalog;
        if (result.needle.isEmpty() && !prefs.enabled("applications"))
            result.message = "Type a query to search enabled providers";
        if (!result.needle.isEmpty()) {
            if (prefs.enabled("windows"))
                result.extra = query.windows;
            if (prefs.enabled("settings"))
                settings(result.extra);
            if (prefs.enabled("workspaces"))
                result.extra.append(query.workspaces);
            if (prefs.enabled("power"))
                power(result.extra);
        }
    }

    // A pinned catalog can be arbitrarily long. Index it once rather than
    // linearly walking it for every match and again in the comparator.
    QHash<QString, qsizetype> pins;
    if (result.catalog && !files)
        for (qsizetype i = 0; i < prefs.pins.size(); ++i)
            pins.insert(prefs.pins.at(i), i);
    const bool home = result.needle.isEmpty() && !files && !windows;
    auto rank = [&](const QList<Entry>& source, bool local) {
        for (qsizetype i = 0; i < source.size(); ++i) {
            if (query.cancelled->load(std::memory_order_relaxed))
                return;
            const auto& item = source.at(i);
            if (files && !local && item.title.startsWith('.') && !result.needle.startsWith('.'))
                continue;
            int value = score(result.needle, item.folded);
            if (!result.needle.isEmpty() && !item.aliases.isEmpty()) {
                // Never construct a fuzzy hit by combining unrelated keywords.
                int alias = score(result.needle, item.aliases, nullptr, false);
                if (alias >= 0)
                    value = qMax(value, qMax(1, qMin(880, alias) - 100));
            }
            if (value < 0)
                continue;
            if (item.kind == Kind::App) {
                const auto used = prefs.recent.constFind(item.target);
                const bool pinned = pins.contains(item.target);
                if (home) {
                    value = pinned ? 2 : used != prefs.recent.cend() ? 1 : 0;
                } else {
                    // A frequently used fuzzy hit must not displace an exact match.
                    value += pinned ? 48 : 0;
                    if (used != prefs.recent.cend())
                        value += qMin(40, used->count);
                }
            } else if (item.kind == Kind::Folder) {
                value += local ? 2 : 1;
            }
            result.hits.append({i, value, local});
        }
    };
    rank(result.extra, true);
    if (result.catalog)
        rank(result.catalog->entries, false);
    if (query.cancelled->load(std::memory_order_relaxed))
        return {};

    auto entry = [&](Hit hit) -> const Entry& {
        return hit.local ? result.extra.at(hit.index) : result.catalog->entries.at(hit.index);
    };
    std::sort(result.hits.begin(), result.hits.end(), [&](Hit a, Hit b) {
        if (a.rank != b.rank)
            return a.rank > b.rank;
        // Catalog indices already compare in title order. Only additions
        // and history ties require string or timestamp comparisons.
        if (!a.local && !b.local && (!home || !a.rank))
            return a.index < b.index;
        const auto& left = entry(a);
        const auto& right = entry(b);
        if (home) {
            if (a.rank == 2)
                return pins.value(left.target) < pins.value(right.target);
            if (a.rank == 1) {
                auto lhs = prefs.recent.value(left.target).last;
                auto rhs = prefs.recent.value(right.target).last;
                if (lhs != rhs)
                    return lhs > rhs;
            }
        }
        if (left.folded != right.folded)
            return left.folded < right.folded;
        if (left.kind != right.kind)
            return left.kind < right.kind;
        return left.target < right.target;
    });
    if (result.hits.isEmpty() && result.message.isEmpty())
        result.message = files     ? "No matching files"
                         : windows ? "No matching windows"
                                   : "No matches";
    if (result.hits.isEmpty() && result.catalog && !result.catalog->error.isEmpty())
        result.message = result.catalog->error;
    return result;
}
} // namespace tunix::search
