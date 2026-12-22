// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <tunix/sysctl.h>

namespace network::configuration {
/** Owns a preflighted list of persistent network assignments in file order.
 * Only net.* assignments are accepted. Provider metadata and authority are
 * validated separately before any writes.
 */
class TuningFile {
public:
    struct Entry {
        char name[sizeof(tunix_sysctl_request::name)]{};
        uint64_t value{};
        size_t ordinal{};
    };

private:
    Entry* entries_{};
    size_t count_{}, capacity_{};

    bool append(const Entry& entry) {
        if (count_ == capacity_) {
            if (capacity_ > SIZE_MAX / (2 * sizeof(Entry)))
                return false;
            const size_t capacity = capacity_ ? 2 * capacity_ : 16;
            auto* grown = static_cast<Entry*>(realloc(entries_, capacity * sizeof(Entry)));
            if (!grown)
                return false;
            entries_ = grown;
            capacity_ = capacity;
        }
        entries_[count_] = entry;
        entries_[count_].ordinal = count_;
        ++count_;
        return true;
    }

    bool line(const char* text, size_t length) {
        size_t at = 0, last = 0;
        auto space = [](char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; };
        if (memchr(text, 0, length))
            return false;
        while (last < length && text[last] != '#')
            ++last;
        while (at < last && space(text[at]))
            ++at;
        while (last > at && space(text[last - 1]))
            --last;
        if (at == last)
            return true;

        Entry e;
        size_t name_end = at;
        while (name_end < last && text[name_end] != '=' && !space(text[name_end]))
            ++name_end;
        const auto name_length = name_end - at;
        if (name_length <= 4 || name_length >= sizeof(e.name) || memcmp(text + at, "net.", 4))
            return false;
        for (size_t i = at; i < name_end; ++i)
            if (!(text[i] == '.' || text[i] == '_' || (text[i] >= 'a' && text[i] <= 'z') ||
                  (text[i] >= '0' && text[i] <= '9')))
                return false;
        memcpy(e.name, text + at, name_length);
        at = name_end;
        while (at < last && space(text[at]))
            ++at;
        if (at == last || text[at++] != '=')
            return false;
        while (at < last && space(text[at]))
            ++at;
        if (at == last)
            return false;
        for (; at < last; ++at) {
            const unsigned digit = unsigned(text[at] - '0');
            if (digit > 9 || e.value > (UINT64_MAX - digit) / 10)
                return false;
            e.value = e.value * 10 + digit;
        }
        return append(e);
    }

    bool unique() {
        if (count_ < 2)
            return true;
        // Check duplicates in O(n log n), then restore application order.
        qsort(entries_, count_, sizeof(Entry), [](const void* a, const void* b) {
            return strcmp(static_cast<const Entry*>(a)->name, static_cast<const Entry*>(b)->name);
        });
        for (size_t i = 1; i < count_; ++i)
            if (!strcmp(entries_[i - 1].name, entries_[i].name))
                return false;
        qsort(entries_, count_, sizeof(Entry), [](const void* a, const void* b) {
            const auto left = static_cast<const Entry*>(a)->ordinal;
            const auto right = static_cast<const Entry*>(b)->ordinal;
            return (left > right) - (left < right);
        });
        return true;
    }

public:
    TuningFile() = default;
    TuningFile(const TuningFile&) = delete;
    TuningFile& operator=(const TuningFile&) = delete;

    ~TuningFile() {
        free(entries_);
    }

    size_t size() const {
        return count_;
    }

    const Entry& operator[](size_t index) const {
        return entries_[index];
    }

    /** Replace the current list only after the complete stream is valid. */
    bool load(FILE* stream) {
        TuningFile prepared;
        char* text = nullptr;
        size_t capacity = 0;
        bool okay = true;
        for (ssize_t bytes; (bytes = getline(&text, &capacity, stream)) >= 0;)
            if (!prepared.line(text, size_t(bytes))) {
                okay = false;
                break;
            }
        free(text);
        if (!okay || ferror(stream) || !feof(stream) || !prepared.unique())
            return false;
        free(entries_);
        entries_ = prepared.entries_;
        count_ = prepared.count_;
        capacity_ = prepared.capacity_;
        prepared.entries_ = nullptr;
        return true;
    }
};
}
