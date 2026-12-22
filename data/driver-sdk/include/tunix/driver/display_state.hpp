// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <tunix/display_presentation.hpp>
#include <stddef.h>

namespace tunix::display {
// Provider-local state. One serialized output owner admits commands and
// receives backend completions. Rights come from the retained endpoint.
enum Right : unsigned { query = 1, render = 2, present = 4, modeset = 8 };

struct Mode {
    uint64_t id;
    uint32_t width, height;
};

inline bool fits(Mode mode, uint64_t stride, uint64_t bytes) {
    return mode.id && mode.width && mode.height && stride >= uint64_t(mode.width) * 4 &&
           stride % 4 == 0 && mode.height <= bytes / stride;
}

inline bool inside(Mode mode, Damage r) {
    return damage_inside(mode.width, mode.height, r);
}

enum class Result { ok, denied, stale, busy, invalid, exhausted, no_memory };

class Output;

/// Construct only at authenticated enrollment. Owner records stay at stable
/// addresses until all admitted operations and backend references retire.
class Lease {
public:
    const Output& output;
    const unsigned rights;

private:
    friend class Output;
    bool live_ = true;

public:
    bool live() const {
        return live_;
    }

    Lease(const Output& output, unsigned rights) : output(output), rights(rights) {}

    Lease(const Lease&) = delete;
};

struct Transaction {
    const Output* output{};
    uint64_t sequence{};
    bool operator==(const Transaction&) const = default;
};

/// Private reservation cleanup. A backend can populate this incrementally;
/// its release function unwinds every acquired charge, pin and allocation.
struct Reservation {
    void* context{};
    void (*release)(void*){};
    Reservation() = default;
    Reservation(const Reservation&) = delete;

    ~Reservation() {
        reset();
    }

    void reset() {
        if (release)
            release(context);
        context = nullptr;
        release = nullptr;
    }

    void transfer_to(Reservation& empty) {
        empty.context = context;
        empty.release = release;
        context = nullptr;
        release = nullptr;
    }
};

class Output {
    uint64_t generation_ = 1, issued_{};
    Transaction candidate_{};
    const Lease* owner_{};
    Mode prepared_{}, active_{};
    Reservation backing_, active_backing_;
    bool submitted_{}, connected_ = true;

    void clear_candidate() {
        backing_.reset();
        candidate_ = {};
        owner_ = nullptr;
        prepared_ = {};
        submitted_ = false;
    }

public:
    uint64_t generation() const {
        return generation_;
    }

    Mode active() const {
        return active_;
    }

    bool connected() const {
        return connected_;
    }

    /// Reserve runs in owner context after inventory lookup. It must neither
    /// dispatch callbacks nor submit hardware commands.
    template <class Reserve>
    Result prepare(const Lease& lease, uint64_t generation, Mode mode, uint64_t stride,
                   uint64_t bytes, Transaction& out, Reserve reserve) {
        if (&lease.output != this || !(lease.rights & modeset))
            return Result::denied;
        if (!connected_ || !lease.live() || generation != generation_)
            return Result::stale;
        if (owner_)
            return Result::busy;
        if (!fits(mode, stride, bytes))
            return Result::invalid;
        if (issued_ == UINT64_MAX || generation_ == UINT64_MAX)
            return Result::exhausted;
        Reservation acquired;
        if (!reserve(acquired))
            return Result::no_memory;
        acquired.transfer_to(backing_);
        owner_ = &lease;
        prepared_ = mode;
        out = candidate_ = {this, ++issued_};
        return Result::ok;
    }

    Result submit(const Lease& lease, Transaction id) {
        if (!owner_ || id != candidate_)
            return Result::stale;
        if (&lease != owner_)
            return Result::denied;
        if (!connected_ || !lease.live())
            return Result::stale;
        if (submitted_)
            return Result::busy;
        submitted_ = true;
        return Result::ok;
    }

    bool abort(const Lease& lease, Transaction id) {
        if (&lease != owner_ || id != candidate_ || submitted_)
            return false;
        clear_candidate();
        return true;
    }

    void revoke(Lease& lease) {
        if (&lease.output != this)
            return;
        lease.live_ = false;
        if (owner_ == &lease && !submitted_)
            clear_candidate();
    }

    /// Replug enrolls a fresh output. Disconnect alone proves no DMA retired.
    void disconnect() {
        connected_ = false;
        if (!submitted_)
            clear_candidate();
    }

    /// Trusted backend confirmation. Transfer prior active backing into a
    /// preallocated retirement record; the backend releases it after fencing.
    bool activated(Transaction id, Reservation& displaced) {
        if (!submitted_ || id != candidate_ || displaced.release)
            return false;
        active_backing_.transfer_to(displaced);
        backing_.transfer_to(active_backing_);
        active_ = prepared_;
        ++generation_;
        clear_candidate();
        return true;
    }

    /// Proof that this submission never activated and no reader remains.
    bool rejected(Transaction id) {
        if (!submitted_ || id != candidate_)
            return false;
        clear_candidate();
        return true;
    }

    /// Final kernel/backend drain proof for a disconnected output. Until then
    /// the device ledger owns this entire record, including across peer death.
    bool quiesced() {
        if (connected_)
            return false;
        clear_candidate();
        active_backing_.reset();
        active_ = {};
        return true;
    }
};

// Per-surface durable completion slot. An unread completion consumes only
// this surface's credit; the device owner can always finish and release pins.
class Surface {
    const Lease& lease_;
    const Lease& renderer_;
    const uint64_t generation_;
    const Mode mode_;
    uint64_t issued_{}, pending_{}, completed_{}, content_{};

public:
    Surface(const Lease& lease, const Lease& renderer, Mode mode, uint64_t initial_content = 0)
        : lease_(lease), renderer_(renderer), generation_(lease.output.generation()), mode_(mode),
          content_(initial_content) {}

    Surface(const Surface&) = delete;

    const Output& output() const {
        return lease_.output;
    }

    uint64_t content_generation() const {
        return content_;
    }

    Mode mode() const {
        return mode_;
    }

    bool in_use() const {
        return pending_ != 0;
    }

    bool pending(uint64_t ticket) const {
        return ticket && ticket == pending_;
    }

    /// One cooperating renderer owns the write side. Once returned, content
    /// identifies the base image for replay. Enrollment fixes the mapping.
    Result acquire(const Lease& renderer, uint64_t& content) const {
        if (&renderer != &renderer_ || &renderer.output != &lease_.output ||
            !(renderer.rights & render))
            return Result::denied;
        if (!renderer.live() || !lease_.live() || !renderer.output.connected() ||
            renderer.output.generation() != generation_)
            return Result::stale;
        if (pending_ || completed_)
            return Result::busy;
        content = content_;
        return Result::ok;
    }

    /// Rectangles are a verified private command snapshot. Full damage has
    /// no rectangle payload. content is the terminal's logical image version.
    Result submit(const Lease& lane, bool full, const Damage* rects, size_t count, uint64_t content,
                  uint64_t& token) {
        if (&lane != &lease_ || !(lane.rights & present))
            return Result::denied;
        if (!lane.live() || !lane.output.connected() || generation_ != lane.output.generation())
            return Result::stale;
        if (pending_ || completed_)
            return Result::busy;
        if (issued_ == UINT64_MAX)
            return Result::exhausted;
        if (!content || content < content_ || (!content_ && !full) ||
            (full ? count != 0 : !count || !rects))
            return Result::invalid;
        for (size_t i = 0; i < count; ++i)
            if (!inside(mode_, rects[i]))
                return Result::invalid;
        content_ = content;
        token = pending_ = ++issued_;
        return Result::ok;
    }

    /// Exact backend release fence, including replacement of direct scanout.
    bool retired(uint64_t token) {
        if (!token || pending_ != token)
            return false;
        completed_ = pending_;
        pending_ = 0;
        return true;
    }

    bool collect(const Lease& lane, uint64_t token) {
        if (&lane != &lease_ || !token || completed_ != token)
            return false;
        completed_ = 0;
        return true;
    }
};

/** Tracks the active reader of a direct scanout plane. The provider pins
 * each Surface at its stable address and serializes hardware completions.
 * Call switched only after the hardware confirms that selection changed
 * and reads of the displaced surface ended. Failed or uncertain commits
 * leave both submissions pending. */
class ScanoutReader {
    const Output& output_;
    Surface* active_{};
    uint64_t ticket_{};

public:
    explicit ScanoutReader(const Output& output) : output_(output) {}

    ScanoutReader(const ScanoutReader&) = delete;

    bool switched(Surface& source, uint64_t ticket) {
        if (&source.output() != &output_ || &source == active_ || !source.pending(ticket))
            return false;
        if (active_ && !active_->retired(ticket_))
            return false;
        active_ = &source;
        ticket_ = ticket;
        return true;
    }

    /// Call after the backend proves the plane has stopped reading all pixels.
    bool drained() {
        if (active_ && !active_->retired(ticket_))
            return false;
        active_ = nullptr;
        ticket_ = 0;
        return true;
    }
};

}
