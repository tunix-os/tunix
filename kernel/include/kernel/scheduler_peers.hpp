// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stdint.h>
#include <stddef.h>

namespace kernel::sched {
/// Bounded topology hints: no thread pointers, allocation, or queue locking.
/// Independent cursors guarantee outside-domain progress even when LLC peers
/// are continually busy. Unknown topology supplies a singleton LLC mask.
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

/// Inputs have one bit per logical CPU and zero padding in the final word.
/// Walk cyclically from each cursor, including its starting word's prefix
/// after wrapping. Leave both published membership sets untouched.
template <class ReadWord, class Visit>
void visit_peers(size_t words, unsigned& position, ReadWord read_word, Visit visit) {
    if (!words)
        return;
    size_t word = (position / 64) % words;
    const uint64_t suffix = UINT64_MAX << (position % 64);
    for (size_t step = 0; step <= words; ++step) {
        auto available = read_word(word);
        if (!step)
            available &= suffix;
        else if (step == words)
            available &= ~suffix;
        while (available) {
            const unsigned chosen = word * 64 + __builtin_ctzll(available);
            available &= available - 1;
            position = chosen + 1;
            if (!visit(chosen))
                return;
        }
        if (++word == words)
            word = 0;
    }
}

template <class ReadWord>
inline Peers peers(unsigned self, size_t words, PeerCursor& cursor, ReadWord read_word) {
    Peers out;
    if (self / 64 >= words)
        return out;
    auto collect = [&](unsigned& position, bool nearby, unsigned quota) {
        visit_peers(
            words, position,
            [&](size_t word) {
                const uint64_t self_bit = word == self / 64 ? uint64_t(1) << (self % 64) : 0;
                return read_word(word, nearby) & ~self_bit;
            },
            [&](unsigned chosen) {
                out.cpus[out.count++] = chosen;
                return --quota != 0;
            });
    };
    collect(cursor.local, true, 2);
    collect(cursor.remote, false, 1);
    return out;
}

inline Peers peers(unsigned self, const uint64_t* online, const uint64_t* llc, size_t words,
                   PeerCursor& cursor) {
    return peers(self, words, cursor, [&](size_t word, bool nearby) {
        return online[word] & (nearby ? llc[word] : ~llc[word]);
    });
}

inline Peers peers(unsigned self, uint64_t online, uint64_t llc, PeerCursor& cursor) {
    return peers(self, &online, &llc, 1, cursor);
}

/// Require a whole task of improvement after the move, rather than trading two
/// equally loaded queues back and forth. Observations are hints, rechecked under
/// source ownership before extraction and under Thread ownership before publish.
constexpr bool useful_move(unsigned source, unsigned destination) {
    return source > destination && source - destination >= 2;
}

/// A fairness event already within 50 us can also service the balance demand.
/// The original due time never moves, so repeated observations cannot defer it
/// indefinitely. Other IRQs may still service the demand at its original time.
constexpr uint64_t balance_event(uint64_t due, uint64_t fairness) {
    if (due == UINT64_MAX || fairness < due || fairness - due <= 50000)
        return fairness;
    return due;
}
}
