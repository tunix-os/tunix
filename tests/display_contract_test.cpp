#include "userspace/services/display/contract.hpp"
#include <cassert>

using namespace tunix::display;
using enum Result;

int main() {
    Mode mode{1, 1920, 1080};
    assert(fits(mode, 7680, 8294400) && !fits(mode, 7680, 8294399));
    assert(!fits(mode, UINT64_MAX - 3, UINT64_MAX));

    unsigned charges = 0;
    Output output;
    Lease admin(output, modeset), peer(output, modeset), reader(output, query);
    auto reserve = [&](Reservation& slot) {
        ++charges;
        slot.context = &charges;
        slot.release = [](void* p) { --*static_cast<unsigned*>(p); };
        return true;
    };
    Transaction first, second;
    auto prepare = [&](const Lease& lease, Transaction& id) {
        return output.prepare(lease, output.generation(), mode, 7680, 8294400, id, reserve);
    };
    assert(output.prepare(admin, 1, mode, 7680, 8294400, first,
                          [&](Reservation& slot) { reserve(slot); return false; }) == no_memory);
    assert(charges == 0 && output.generation() == 1);
    assert(prepare(reader, first) == denied && prepare(admin, first) == ok);
    assert(!output.abort(peer, first) && output.abort(admin, first) && charges == 0);
    assert(prepare(admin, second) == ok);
    assert(output.submit(admin, first) == stale && output.submit(peer, second) == denied);
    assert(output.submit(admin, second) == ok && !output.abort(admin, second));
    Reservation old;
    assert(!output.activated(first, old) && output.activated(second, old));
    assert(!output.activated(second, old) && output.active().id == mode.id);

    Lease renderer(output, render), lane(output, present), slow(output, present);
    Surface front(lane, renderer, mode), back(lane, renderer, mode), stalled(slow, renderer, mode);
    uint64_t a, b, c, content;
    Damage edits[]{{0, 0, 8, 16}, {1912, 1064, 8, 16}};
    assert(front.acquire(lane, content) == denied && front.acquire(renderer, content) == ok && !content);
    assert(front.submit(lane, false, edits, 2, 1, a) == invalid);
    assert(front.submit(lane, true, nullptr, 0, 1, a) == ok);
    assert(stalled.submit(slow, true, nullptr, 0, 1, c) == ok && stalled.retired(c));
    assert(back.submit(lane, true, nullptr, 0, 2, b) == ok);
    assert(front.acquire(renderer, content) == busy && front.retired(a));
    assert(!front.collect(slow, a) && front.collect(lane, a));
    assert(front.acquire(renderer, content) == ok && content == 1);
    // Reconstruct frame 3 from this buffer's frame 1, replaying both edits.
    assert(front.submit(lane, false, edits, 2, 3, a) == ok);
    assert(stalled.submit(slow, true, nullptr, 0, 2, c) == busy);
    assert(back.retired(b) && back.collect(lane, b));
    edits[1].width = UINT32_MAX;
    assert(back.submit(lane, false, edits, 2, 4, b) == invalid);
    assert(back.content_generation() == 2);

    output.revoke(lane);
    assert(output.active().id == mode.id && front.in_use());
    assert(front.retired(a) && !front.retired(a));
    assert(back.submit(lane, true, nullptr, 0, 4, b) == stale);
    assert(prepare(admin, first) == ok && output.submit(admin, first) == ok);
    assert(output.activated(first, old) && charges == 2);
    old.reset(); // Backend proved displaced scanout is idle.
    assert(charges == 1 && !output.quiesced());
    assert(prepare(admin, first) == ok && output.submit(admin, first) == ok);
    output.disconnect();
    assert(charges == 2 && !output.abort(admin, first));
    assert(!output.rejected(second) && output.rejected(first) && charges == 1);
    assert(prepare(admin, second) == stale && output.quiesced() && charges == 0);
}
