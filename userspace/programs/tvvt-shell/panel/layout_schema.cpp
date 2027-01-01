// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "layout_store.hpp"

#include <QJsonArray>
#include <QSet>
#include <algorithm>
#include <cmath>

namespace tunix::shell {
namespace {

bool key(const QJsonValue& value) {
    // Identifiers are opaque, never executable paths or URLs.
    const auto s = value.toString();
    if (s.isEmpty())
        return false;
    for (auto c : s)
        if (!c.isLetterOrNumber() && c != '-' && c != '_' && c != '.')
            return false;
    return s != "." && s != "..";
}

bool choice(const QJsonValue& v, std::initializer_list<const char*> names) {
    if (v.isUndefined())
        return true;
    return std::any_of(names.begin(), names.end(), [&](auto s) { return v == s; });
}

bool number(const QJsonValue& v, double min, double max = INT_MAX, bool integral = true) {
    if (v.isUndefined())
        return true;
    const double n = v.toDouble(-1);
    return v.isDouble() && n >= min && n <= max && (!integral || std::trunc(n) == n);
}

bool color(const QJsonValue& v) {
    if (v.isUndefined() || v == "")
        return true;
    const auto text = v.toString();
    if (text.size() != 7 || text.front() != '#')
        return false;
    for (auto ch : QStringView(text).sliced(1))
        if (!QStringView(u"0123456789abcdefABCDEF").contains(ch))
            return false;
    return true;
}

bool target(const QJsonObject& o) {
    if (o.contains("output") && o["output"].toString().isEmpty())
        return false;
    if (o.contains("except") && !o["except"].isArray())
        return false;
    for (const auto& entry : o["except"].toArray())
        if (entry.toString().isEmpty())
            return false;
    return true;
}

bool widget(const QJsonObject& o) {
    if (!key(o["type"]) || (o.contains("settings") && !o["settings"].isObject()))
        return false;
    const auto s = o["settings"].toObject();
    for (auto k : {"label", "format", "text"})
        if (s.contains(k) && !s[k].isString())
            return false;
    for (auto k : {"iconsOnly", "showDate", "showSeconds", "stretch", "showIcon", "graph", "value"})
        if (s.contains(k) && !s[k].isBool())
            return false;
    if (s.contains("qml") && (!s["qml"].isString() || s["qml"].toString().isEmpty()))
        return false;
    if (!number(s["access"], 0, 4))
        return false;
    if (s.contains("custom") && !s["custom"].isObject())
        return false;
    return number(s["size"], 0) && number(s["minWidth"], 0) &&
           number(s["offset"], -24 * 60, 24 * 60) && color(s["color"]);
}

} // namespace

QString layoutError(const QJsonObject& doc) {
    if (doc["version"].toInt() != 1)
        return "Unsupported layout version";
    if (!doc["panels"].isArray() || (doc.contains("desktop") && !doc["desktop"].isArray()))
        return "Expected panel and desktop lists";
    if (doc.contains("snap") && !doc["snap"].isBool())
        return "Invalid grid setting";
    QSet<QString> ids;
    auto unique = [&](const QJsonObject& object) {
        if (!key(object["id"]))
            return false;
        const auto id = object["id"].toString();
        if (ids.contains(id))
            return false;
        ids.insert(id);
        return true;
    };
    for (const auto& value : doc["panels"].toArray()) {
        const auto p = value.toObject();
        if (!unique(p))
            return "Missing or duplicate panel ID";
        if (!target(p) || !choice(p["edge"], {"top", "bottom", "left", "right"}) ||
            !choice(p["align"], {"start", "center", "end"}) ||
            !choice(p["visibility"], {"always", "overlay", "auto", "dodge"}) ||
            !number(p["height"], 1) || !number(p["length"], 1, 100) ||
            !number(p["opacity"], 0, 1, false) || !number(p["gap"], 0) || !number(p["margin"], 0) ||
            !number(p["radius"], 0) || !color(p["color"]) || !color(p["border"]) ||
            (p.contains("floating") && !p["floating"].isBool()))
            return "Invalid geometry or appearance for panel " + p["id"].toString();
        if (!p["zones"].isObject())
            return "Expected panel zones";
        const auto zones = p["zones"].toObject();
        for (auto it = zones.begin(); it != zones.end(); ++it) {
            if (!choice(it.key(), {"start", "center", "end"}) || !it.value().isArray())
                return "Expected start, center or end widget lists";
            for (const auto& entry : it.value().toArray()) {
                const auto item = entry.toObject();
                if (!unique(item))
                    return "Missing or duplicate widget ID";
                if (!widget(item))
                    return "Invalid widget " + item["id"].toString();
            }
        }
    }
    for (const auto& value : doc["desktop"].toArray()) {
        const auto item = value.toObject();
        if (!unique(item) || !widget(item) || !target(item) || !number(item["x"], 0, 1, false) ||
            !number(item["y"], 0, 1, false) || !number(item["width"], 1) ||
            !number(item["height"], 1))
            return "Invalid desktop widget";
    }
    const auto wall = doc["wallpaper"].toObject();
    if ((doc.contains("wallpaper") && !doc["wallpaper"].isObject()) || !color(wall["color"]) ||
        !choice(wall["fit"], {"fill", "fit", "stretch"}) ||
        (wall.contains("path") && wall["path"] != "" && !wall["path"].toString().startsWith('/')))
        return "Invalid wallpaper";
    return {};
}
} // namespace tunix::shell
