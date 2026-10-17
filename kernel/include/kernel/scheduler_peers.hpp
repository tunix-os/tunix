#pragma once
#include <stdint.h>
#include <stddef.h>

namespace kernel::sched {
// Bounded topology hints: no thread pointers, allocation, or queue locking.
// Independent cursors guarantee outside-domain progress even when LLC peers
// are continually busy. Unknown topology supplies a singleton LLC mask.
struct PeerCursor {
    unsigned local = 0, remote = 0;
};

struct Peers {
    unsigned cpus[3]{};
    size_t count = 0;
};

inline unsigned next_peer(uint64_t& mask, unsigned& cursor) {
    // Caller supplies a nonempty set; ctz(0) is undefined.
    const auto suffix = mask & (UINT64_MAX << (cursor & 63));
    const auto chosen = unsigned(__builtin_ctzll(suffix ? suffix : mask));
    mask &= ~(1ull << chosen);
    cursor = (chosen + 1) & 63;
    return chosen;
}

inline Peers peers(unsigned self, uint64_t online, uint64_t llc, PeerCursor& cursor) {
    Peers out;
    if (self >= 64)
        return out;
    online &= ~(1ull << self);
    auto local = online & llc, remote = online & ~llc;
    for (unsigned i = 0; i < 2 && local; ++i)
        out.cpus[out.count++] = next_peer(local, cursor.local);
    if (remote)
        out.cpus[out.count++] = next_peer(remote, cursor.remote);
    return out;
}

// Require a whole task of improvement after the move, rather than trading two
// equally loaded queues back and forth. Observations are hints, rechecked under
// source ownership before extraction and under Thread ownership before publish.
constexpr bool useful_move(unsigned source, unsigned destination) {
    return source > destination && source - destination >= 2;
}

// A fairness event already within 50 us can also service the balance demand.
// The original due time never moves, so repeated observations cannot defer it
// indefinitely. Other IRQs may still service the demand at its original time.
constexpr uint64_t balance_event(uint64_t due, uint64_t fairness) {
    if (due == UINT64_MAX || fairness < due || fairness - due <= 50000)
        return fairness;
    return due;
}
}
