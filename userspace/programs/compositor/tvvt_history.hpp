// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

/** History owns completed rows. The viewport follows a row identity while
 * new output arrives and falls forward only if that row has been evicted. */
template <typename Cell> class TerminalHistory {
public:
    struct Row {
        Row *older, *newer;
        unsigned columns;
        bool wrapped;
        Cell cells[];
    };

    Row *first{}, *last{}, *view{};
    size_t budget = 8 * 1024 * 1024;
    size_t used{};

    ~TerminalHistory() {
        while (first)
            evict();
    }

    void limit(size_t bytes) {
        budget = bytes;
        while (used > budget)
            evict();
    }

    void push(const Cell* cells, unsigned cols, bool wrapped) {
        const size_t bytes = sizeof(Row) + size_t(cols) * sizeof(*cells);
        if (bytes > budget)
            return;
        while (bytes > budget - used)
            evict();
        auto* row = static_cast<Row*>(malloc(bytes));
        if (!row)
            return;
        row->older = last;
        row->newer = nullptr;
        row->columns = cols;
        row->wrapped = wrapped;
        memcpy(row->cells, cells, cols * sizeof(*cells));
        if (last)
            last->newer = row;
        else
            first = row;
        last = row;
        used += bytes;
    }

    void move(int steps) {
        while (steps > 0) {
            if (!view)
                view = last;
            else if (view->older)
                view = view->older;
            else
                break;
            --steps;
        }
        while (steps < 0 && view) {
            view = view->newer;
            ++steps;
        }
    }

private:
    void evict() {
        auto* retired = first;
        first = first->newer;
        if (view == retired)
            view = first;
        if (first)
            first->older = nullptr;
        else
            last = nullptr;
        used -= sizeof(Row) + size_t(retired->columns) * sizeof(Cell);
        free(retired);
    }
};
