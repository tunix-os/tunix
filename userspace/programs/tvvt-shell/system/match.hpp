// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once

#include <QString>
#include <QList>
#include <algorithm>

namespace tunix::search {

/// The catalog folds strings once. Keep matching linear in the lengths of
/// needle and candidate. Only materialized delegates need the highlight runs.
inline int score(QStringView needle, QStringView text, QList<qsizetype>* hits = nullptr,
                 bool fuzzy = true) {
    if (needle.isEmpty())
        return 0;
    if (text.size() < needle.size())
        return -1;

    // A cheaper test for the common exact/prefix cases. Prefer a later
    // contiguous word to scattered matches starting at the first letter.
    qsizetype pos = text.indexOf(needle);
    if (pos >= 0) {
        if (hits)
            for (qsizetype i = 0; i < needle.size(); ++i)
                hits->append(pos + i);
        if (!pos)
            return needle.size() == text.size() ? 1200 : 950;
        return (!text.at(pos - 1).isLetterOrNumber() ? 840 : 740) - qMin<qsizetype>(pos, 60);
    }

    if (!fuzzy)
        return -1;
    int value = 350;
    qsizetype at = 0;
    for (QChar ch : needle) {
        pos = text.indexOf(ch, at);
        if (pos < 0) {
            if (hits)
                hits->clear();
            return -1;
        }
        if (hits)
            hits->append(pos);
        if (value < 620) {
            if (pos == 0 || !text.at(pos - 1).isLetterOrNumber())
                value += 34;
            if (pos == at)
                value += 17;
            else
                value -= qMin<qsizetype>(pos - at, 14);
            value = qMax(value, 1);
        }
        at = pos + 1;
    }
    return value;
}

/// Escape the original text before adding any markup. A file, window or
/// desktop entry can contain arbitrary text, including apparent HTML.
inline QString highlight(const QString& label, const QString& needle, const QString& color) {
    if (needle.isEmpty())
        return label.toHtmlEscaped();
    const QString folded = label.toCaseFolded();
    QList<qsizetype> hits;
    if (folded.size() != label.size() || score(needle, folded, &hits) < 0)
        return label.toHtmlEscaped();

    QString result;
    const QStringView text(label);
    qsizetype last = 0;
    for (qsizetype i = 0; i < hits.size(); ++i) {
        qsizetype start = hits[i];
        while (i + 1 < hits.size() && hits[i + 1] == hits[i] + 1)
            ++i;
        // Never insert a formatting tag between the halves of a surrogate.
        if (text[start].isLowSurrogate() || text[hits[i]].isHighSurrogate())
            return label.toHtmlEscaped();
        result += text.sliced(last, start - last).toString().toHtmlEscaped();
        last = hits[i] + 1;
        result += "<font color=\"" + color + "\"><b>" +
                  text.sliced(start, last - start).toString().toHtmlEscaped() + "</b></font>";
    }
    return result + text.sliced(last).toString().toHtmlEscaped();
}

} // namespace tunix::search
