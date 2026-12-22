// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/log_ring.hpp>
#include <kernel/format.hpp>
#include <cassert>
#include <thread>
#include <atomic>
#include <cstring>

using namespace kernel::logging;

bool bounded(char* out, unsigned capacity, const char* text, ...) {
    unsigned used = 0;
    va_list args;
    va_start(args, text);
    const auto result = kernel::format::write(text, args, [&](char c) {
        if (used == capacity)
            return false;
        out[used++] = c;
        return true;
    });
    va_end(args);
    return result;
}

int main() {
    uint64_t bytes = UINT64_MAX;
    auto budget = [&](const char* value) {
        return parse_buffer_size(reinterpret_cast<const uint8_t*>(value), strlen(value), bytes);
    };
    assert(budget("0") && !bytes);
    assert(budget("1025") && bytes == 2048);
    assert(budget("3m") && bytes == 4 * 1024 * 1024);
    assert(budget("4G") && bytes == uint64_t(2) * 1024 * 1024 * 1024);
    assert(!budget("7KB") && !budget("M") && !budget("18446744073709551616"));
    char text[64]{};
    assert(bounded(text, sizeof(text), "%s %u %x %c %%", "test", uint64_t(12), uint64_t(255), 'a'));
    assert(!strcmp(text, "test 12 0xff a %"));
    memset(text, 0, sizeof(text));
    assert(!bounded(text, 4, "%s", "long string") && !memcmp(text, "long", 4));
    tunix_log_record storage[4]{};
    Ring ring{storage, 4};
    tunix_log_record message{};
    for (unsigned i = 0; i < 6; ++i) {
        message.cpu = i;
        assert(ring.append(message));
    }
    Cursor cursor, next;
    tunix_log_record out{};
    auto limit = ring.end();
    assert(ring.read(cursor, limit, out, next) == Read::record && out.lost == 2);
    cursor = next;
    // A faulted copyout can retry the same cursor without consuming anything.
    assert(ring.read(cursor, limit, out, next) == Read::record && out.sequence == 3 &&
           out.cpu == 2);
    assert(ring.read(cursor, limit, out, next) == Read::record && out.sequence == 3);
    for (unsigned i = 0; i < 20; ++i)
        assert(ring.append(message));
    assert(ring.read(cursor, limit, out, next) == Read::record && out.lost == 4);
    cursor = next;
    assert(ring.read(cursor, limit, out, next) == Read::empty && !ring.ready(cursor, limit));

    tunix_log_record mixed_storage[64]{};
    Ring mixed{mixed_storage, 64};
    Cursor console_cursor;
    for (unsigned i = 0; i < 40; ++i)
        assert(mixed.append(message));
    assert(!mixed.ready(console_cursor, mixed.deferred_end(console_cursor)));
    for (unsigned i = 0; i < 24; ++i) {
        message.cpu = i;
        assert(mixed.append(message, true));
    }
    assert(mixed.append(message));
    auto console_end = mixed.deferred_end(console_cursor);
    assert(console_cursor.sequence == 41 && console_end.sequence == 64);
    for (unsigned i = 0; i < 24; ++i) {
        assert(mixed.read(console_cursor, console_end, out, next) == Read::record && out.cpu == i &&
               out.sequence == 41 + i);
        console_cursor = next;
    }
    assert(!mixed.ready(console_cursor, console_end));
    assert(mixed.read(console_cursor, mixed.end(), out, next) == Read::record &&
           out.sequence == 65);

    static tunix_log_record concurrent_storage[31];
    static Ring concurrent{concurrent_storage, 31};
    std::atomic<unsigned> finished{};
    constexpr unsigned writers = 4, rounds = 10000;
    std::thread threads[writers];
    for (unsigned i = 0; i < writers; ++i)
        threads[i] = std::thread([&, i] {
            tunix_log_record r{};
            r.cpu = i;
            r.text[0] = char(i);
            for (unsigned j = 0; j < rounds; ++j)
                concurrent.append(r);
            ++finished;
        });
    cursor = {};
    uint64_t messages = 0, lost = 0;
    while (finished != writers || concurrent.ready(cursor, {})) {
        if (concurrent.read(cursor, {}, out, next) != Read::record)
            continue;
        if (out.flags & TU_LOG_LOSS)
            lost += out.lost;
        else {
            assert(out.cpu < writers && out.text[0] == char(out.cpu));
            ++messages;
        }
        cursor = next;
    }
    for (auto& thread : threads)
        thread.join();
    assert(messages + lost == writers * rounds);
}
