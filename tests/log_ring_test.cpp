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
    char text[64]{};
    assert(bounded(text, sizeof(text), "%s %u %x %c %%", "test", uint64_t(12), uint64_t(255), 'a'));
    assert(!strcmp(text, "test 12 0xff a %"));
    memset(text, 0, sizeof(text));
    assert(!bounded(text, 4, "%s", "long string") && !memcmp(text, "long", 4));
    Ring<4> ring;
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

    static Ring<32> concurrent;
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
