// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "display_layout.hpp"
#include <algorithm>
#include <limits>

namespace displays {
namespace {

bool adjacent(QRectF a, QRectF b) {
    qreal x = std::min(a.right(), b.right()) - std::max(a.left(), b.left());
    qreal y = std::min(a.bottom(), b.bottom()) - std::max(a.top(), b.top());
    return (!x && y > 0) || (!y && x > 0);
}

bool connected(const Heads& heads) {
    QVector<int> queue;
    QVector<bool> visited(heads.size());
    for (int i = 0; i < heads.size(); ++i) {
        if (heads[i].role == Primary) {
            queue.append(i);
            visited[i] = true;
        }
    }
    for (int i = 0; i < queue.size(); ++i) {
        auto a = heads[queue[i]].box();
        for (int j = 0; j < heads.size(); ++j) {
            if (j == queue[i] || !heads[j].independent())
                continue;
            auto b = heads[j].box();
            if (a.intersects(b))
                return false;
            if (!visited[j] && adjacent(a, b)) {
                queue.append(j);
                visited[j] = true;
            }
        }
    }
    for (int i = 0; i < heads.size(); ++i)
        if (!visited[i] && heads[i].independent())
            return false;
    return true;
}

struct Axis {
    qreal point;
    bool aligned;
};

Axis align(qreal origin, qreal size, qreal start, qreal length, qreal tolerance) {
    const qreal middle = qRound64(start + (length - size) / 2);
    Axis best{std::clamp(origin, start - size + 1, start + length - 1), false};
    for (qreal line : {start, start + length - size, middle}) {
        if (std::abs(line - origin) <= tolerance) {
            tolerance = std::abs(line - origin);
            best = {line, true};
        }
    }
    return best;
}

} // namespace

void arrange(Heads& heads) {
    qint64 x = 0;
    for (auto& head : heads) {
        if (!head.independent())
            continue;
        head.origin = {int(std::min<qint64>(x, INT_MAX)), 0};
        x += head.logical().width();
    }
}

void reflow(Heads& heads, int changed, QRectF previous) {
    if (connected(heads))
        return;
    const auto current = heads[changed].box();
    if (heads[changed].independent() && previous.isValid()) {
        // Shift the monitors beyond each moved edge as a group. Preserve
        // explicit offsets, including those above or to the left of primary.
        for (auto& h : heads) {
            if (!h.independent() || &h == &heads[changed])
                continue;
            const auto box = h.box();
            qreal x = box.left(), y = box.top();
            if (x >= previous.right())
                x += current.width() - previous.width();
            if (y >= previous.bottom())
                y += current.height() - previous.height();
            if (x < INT_MIN || x > INT_MAX || y < INT_MIN || y > INT_MAX)
                return arrange(heads);
            h.origin = {int(x), int(y)};
        }
    }
    if (!connected(heads))
        arrange(heads);
}

bool snap(Heads& heads, int selected, QPointF candidate, qreal tolerance) {
    auto& h = heads[selected];
    auto size = h.logical();
    QPoint prior = h.origin, best = prior;
    qreal score = std::numeric_limits<qreal>::infinity();
    auto consider = [&](qreal x, qreal y, bool aligned) {
        if (x < INT_MIN || x > INT_MAX || y < INT_MIN || y > INT_MAX)
            return;
        auto offset = QPointF(x, y) - candidate;
        auto d = QPointF::dotProduct(offset, offset);
        // Two neighbors can offer the same edge. Within the snap radius,
        // favor a shared corner or center over an arbitrary point on it.
        if (aligned)
            d -= tolerance * tolerance;
        if (d >= score)
            return;
        h.origin = QPointF(x, y).toPoint();
        if (connected(heads)) {
            score = d;
            best = h.origin;
        }
    };
    for (const auto& peer : std::as_const(heads)) {
        if (&peer == &h || !peer.independent())
            continue;
        const QRectF box = peer.box();
        const auto x = align(candidate.x(), size.width(), box.left(), box.width(), tolerance);
        const auto y = align(candidate.y(), size.height(), box.top(), box.height(), tolerance);
        consider(box.left() - size.width(), y.point, y.aligned);
        consider(box.right(), y.point, y.aligned);
        consider(x.point, box.top() - size.height(), x.aligned);
        consider(x.point, box.bottom(), x.aligned);
    }
    h.origin = best;
    return best != prior;
}

} // namespace displays
