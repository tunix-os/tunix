#pragma once
#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace network::configuration {
/** Pure, all-or-nothing parser for persistent provider tuning.
 * Only net.* assignments are accepted. Provider metadata/authority is validated
 * separately before any writes. No shell expansion, includes or implicit retry.
 */
struct TuningFile {
    static constexpr unsigned maximum = 32, maximum_bytes = 8192;

    struct Entry {
        char name[64]{};
        uint64_t value{};
    } entries[maximum];

    unsigned count{};

    static bool parse(const char* text, size_t bytes, TuningFile& result) {
        if (bytes > maximum_bytes || (bytes && !text))
            return false;
        TuningFile prepared;
        size_t at = 0;
        auto space = [](char c) { return c == ' ' || c == '\t' || c == '\r'; };
        while (at < bytes) {
            size_t end = at;
            while (end < bytes && text[end] != '\n')
                ++end;
            size_t last = at;
            while (last < end && text[last] != '#')
                ++last;
            while (at < last && space(text[at]))
                ++at;
            while (last > at && space(text[last - 1]))
                --last;
            if (at != last) {
                if (prepared.count == maximum)
                    return false;
                auto& e = prepared.entries[prepared.count];
                size_t name_end = at;
                while (name_end < last && text[name_end] != '=' && !space(text[name_end]))
                    ++name_end;
                const auto length = name_end - at;
                if (length <= 4 || length >= sizeof(e.name) || memcmp(text + at, "net.", 4))
                    return false;
                for (size_t i = at; i < name_end; ++i)
                    if (!(text[i] == '.' || text[i] == '_' || (text[i] >= 'a' && text[i] <= 'z') ||
                          (text[i] >= '0' && text[i] <= '9')))
                        return false;
                memcpy(e.name, text + at, length);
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
                for (unsigned i = 0; i < prepared.count; ++i)
                    if (!strcmp(e.name, prepared.entries[i].name))
                        return false;
                ++prepared.count;
            }
            at = end + (end < bytes);
        }
        result = prepared;
        return true;
    }
};
}
