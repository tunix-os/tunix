// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/block_device.hpp>
#include <kernel/owned_array.hpp>

namespace kernel::block::detail {
/** Persistent completion-driven read/write window. The owner retains Device,
 * spans, destination/source storage, scratch and WriteOwner through finish().
 * advance(false) submits/reaps available work without waiting for device I/O;
 * finish drains every accepted ticket, including after admission failure.
 * Single caller at a time; no lock or worker ownership crosses calls. Scratch
 * is temporary gather/scatter space. Only independent WriteSnapshot ranges
 * can be borrowed, never the shared scratch buffer. The enclosing
 * owner serializes access if several windows share scratch.
 *
 * Check done(), not result()==none, for completion. Drain before destruction;
 * destruction itself neither waits nor cancels accepted device requests.
 * @see @ref md_docs_2vm-cache "Cache I/O lifetime"
 */
template <bool Write, typename Span> class RangeWindow {
public:
    RangeWindow(const Device& d, const Span* s, unsigned n, void* buffer, size_t bytes,
                unsigned concurrency, const WriteOwner* authority,
                void (*copier)(void*, const void*, size_t), Service kind, bool reserve = true,
                WriteSnapshot* snapshot = nullptr)
        : device(d), spans(s), count(n), scratch(buffer), capacity(bytes), depth(concurrency),
          owner(authority), copy(copier), service(kind), allow_reserve(reserve), image(snapshot) {
        error = validate();
    }

    RangeWindow(const RangeWindow&) = delete;
    RangeWindow& operator=(const RangeWindow&) = delete;

    /// True once no accepted tickets remain and all spans finished or were refused.
    bool done() const {
        return !active && (cursor == count || error != Error::none);
    }

    /// Accepted tickets still owned by this window, including completed but unreaped I/O.
    unsigned outstanding() const {
        return active;
    }

    /** Current error, not a completion predicate. Write admission failure after
     * any accepted work becomes I/O error so callers cannot replay a prefix. */
    Error result() const {
        return Write && submitted && (error == Error::busy || error == Error::no_memory) ? Error::io
                                                                                         : error;
    }

    /// Permit a foreground drain to borrow reserved credits for an unsubmitted suffix.
    void enable_progress() {
        allow_reserve = true;
    }

    /// Drain accepted tickets and any remaining admissible spans; may sleep.
    Error finish() {
        advance(true);
        return result();
    }

    /// Issue work without copying read destinations or waiting for completions.
    void submit_only() {
        advance(false, false);
    }

    /// Read cancellation suppresses scatter and abandons only unsubmitted work.
    /// Accepted tickets still drain into scratch; no device cancellation is assumed.
    void discard() {
        static_assert(!Write);
        discard_read = true;
        cursor = count;
    }

    /** Refill on each completion instead of waiting for an entire batch.
     * Nonblocking progress retains unfinished work; collect=false only submits.
     * Callers must make read destinations writable before allowing collection. */
    void advance(bool blocking, bool collect = true) {
        while (cursor < count || active) {
            uint64_t sequence = 0;
            const bool observable = observe(device, sequence) == Error::none;
            while (error == Error::none && active < depth && cursor < count) {
                auto& p = pending[active];
                plan(p, cursor, limit);
                auto result = issue(p, service);
                // Bulk requests use ordinary credits. A fully refused window may
                // borrow one prepaid progress slot; no accepted work is resubmitted.
                if (allow_reserve && (result == Error::busy || result == Error::no_memory) &&
                    !active && service == Service::ordinary &&
                    spans[p.first].bytes <= Queue::reserve_bytes) {
                    // Reserved progress remains 64 KiB even when ordinary commands
                    // negotiate a larger payload. Split only the unsubmitted suffix.
                    const auto reserved_limit =
                        limit < Queue::reserve_bytes ? limit : Queue::reserve_bytes;
                    plan(p, cursor, reserved_limit);
                    result = issue(p, Service::writeback);
                }
                if (result != Error::none) {
                    if (active && (result == Error::busy || result == Error::no_memory))
                        break;
                    if (!blocking && submitted &&
                        (result == Error::busy || result == Error::no_memory))
                        return; // A retained suffix retries without replaying accepted work.
                    error = result;
                    break;
                }
                ++active;
                submitted = true;
                cursor = p.end;
            }
            if (error != Error::none) {
                if (blocking)
                    while (active)
                        complete(pending[active - 1]);
                return;
            }
            if (!active)
                continue;
            if (!collect)
                return;
            bool retired = false, contention = false;
            if (observable)
                for (unsigned i = 0; i < active; ++i) {
                    auto& p = pending[i];
                    Lifecycle::State state;
                    Error result;
                    const auto polled = poll(p.io, state, result);
                    if (polled == Error::busy) {
                        contention = true;
                        continue;
                    }
                    if (polled != Error::none) {
                        error = polled;
                        break;
                    }
                    if (state == Lifecycle::State::complete ||
                        state == Lifecycle::State::quarantined) {
                        complete(p);
                        retired = true;
                        break; // Refill immediately, before waiting for the rest.
                    }
                }
            if (error != Error::none || retired)
                continue;
            if (!blocking)
                return; // Accepted tickets and borrowed spans remain owned by this window.
            if (observable && !contention) {
                bool changed;
                if (auto result = wait_activity(device, sequence, UINT64_MAX, changed);
                    result != Error::none)
                    error = result;
            } else {
                // Legacy adapters and transient ledger-lock contention retain a
                // bounded blocking fallback. No poll-only busy loop or lost wakeup.
                complete(pending[0]);
            }
        }
    }

private:
    const Device& device;
    const Span* spans;
    unsigned count;
    void* scratch;
    size_t capacity;
    unsigned depth;
    const WriteOwner* owner;
    void (*copy)(void*, const void*, size_t);
    Service service;
    bool allow_reserve;
    WriteSnapshot* image;
    unsigned sector = 0;
    size_t limit = 0; ///< Maximum command size including contiguous snapshot loans.

    struct Run {
        unsigned first, end;
        size_t bytes;
        bool direct;
    };

    struct Pending : Run {
        Io io;
    };

    // The device limit applies to every request. Scratch limits only
    // commands that need gather/scatter. Two distinct slices can bypass
    // gather only when both the media and the sealed allocation line up.
    bool append(Run& r, unsigned next, size_t maximum) const {
        const auto& s = spans[next];
        if (s.offset != spans[r.first].offset + r.bytes || s.bytes > maximum - r.bytes)
            return false;
        const auto start = uintptr_t(spans[r.first].data);
        const auto address = uintptr_t(s.data);
        const bool direct =
            Write && image && r.direct && address >= start && address - start == r.bytes;
        if (!direct && r.bytes + s.bytes > capacity)
            return false;
        r.direct = direct;
        r.bytes += s.bytes;
        ++r.end;
        return true;
    }

    void plan(Run& r, unsigned first, size_t maximum) const {
        r = {first, first + 1, spans[first].bytes, true};
        while (r.end < count && append(r, r.end, maximum)) {
        }
    }

    // Keep the common contiguous path allocation-free. Extra ticket metadata
    // belongs to this flight only, even when another flight shares scratch.
    static constexpr unsigned inline_depth = 4;
    Pending local[inline_depth];
    OwnedArray<Pending> extra;
    Pending* pending = local;

    unsigned cursor = 0; ///< First unsubmitted span; accepted work never rewinds this cursor.
    unsigned active = 0; ///< Number of live Pending slots, not device execution depth.
    bool submitted = false, discard_read = false;
    Error error = Error::none;

    Error validate() {
        sector = device.geometry.sector_bytes;
        if (!spans || !count || count > read_span_limit || !scratch || !capacity ||
            capacity > range_scratch_limit || depth > read_span_limit || !sector ||
            (Write && !copy))
            return Error::invalid;
        const auto maximum = uint64_t(device.geometry.max_sectors) * sector;
        const auto admitted = maximum < capacity ? size_t(maximum) : capacity;
        limit = admitted;
        if (service == Service::writeback && limit > Queue::reserve_bytes)
            limit = Queue::reserve_bytes;
        else if (Write && image && service == Service::ordinary &&
                 device.operations.submit_snapshot)
            limit = maximum;
        // Preflight precedes any submission. Count only commands that
        // survive adjacency and transfer-limit merging, not raw fragments.
        unsigned commands = 0;
        Run run{};
        for (unsigned i = 0; i < count; ++i) {
            const auto& s = spans[i];
            if (image && (!Write || !image->contains(s.data, s.bytes)))
                return Error::invalid;
            if (!s.data || !s.bytes || s.bytes > capacity || s.bytes > limit || s.offset % sector ||
                s.bytes % sector || s.bytes > UINT64_MAX - s.offset ||
                s.offset / sector >= device.geometry.sectors ||
                s.bytes / sector > device.geometry.sectors - s.offset / sector)
                return Error::range;
            if (!i || !append(run, i, limit)) {
                ++commands;
                run = {i, i + 1, s.bytes, true};
            }
        }
        if (!depth)
            depth = device.geometry.queue_depth ? device.geometry.queue_depth : inline_depth;
        if (depth > commands)
            depth = commands;
        if (depth > inline_depth) {
            if (extra.allocate(depth))
                pending = extra.data;
            else
                depth = inline_depth; // Still drain the same plan under memory pressure.
        }
        return Error::none;
    }

    void bytes_copy(void* out, const void* in, size_t bytes) {
        if (copy)
            copy(out, in, bytes);
        else
            for (size_t i = 0; i < bytes; ++i)
                static_cast<unsigned char*>(out)[i] = static_cast<const unsigned char*>(in)[i];
    }

    Error issue(Pending& p, Service kind) {
        const void* data = nullptr;
        WriteSnapshot* loan = nullptr;
        if constexpr (Write) {
            if (p.direct) {
                data = spans[p.first].data;
                loan = image;
            } else {
                auto* out = static_cast<unsigned char*>(scratch);
                for (unsigned j = p.first; j < p.end; ++j) {
                    bytes_copy(out, spans[j].data, spans[j].bytes);
                    out += spans[j].bytes;
                }
                data = scratch;
            }
        }
        return submit(device,
                      {Write ? Operation::write : Operation::read, spans[p.first].offset / sector,
                       uint32_t(p.bytes / sector), p.bytes, kind},
                      data, p.io, owner, loan);
    }

    void complete(Pending& p) {
        Error result;
        if constexpr (Write) {
            result = wait(p.io);
        } else {
            const bool direct = !discard_read && p.direct;
            result = wait(p.io, direct ? spans[p.first].data : scratch, p.bytes);
            if (result == Error::none && !direct && !discard_read) {
                auto* in = static_cast<unsigned char*>(scratch);
                for (unsigned j = p.first; j < p.end; ++j) {
                    bytes_copy(spans[j].data, in, spans[j].bytes);
                    in += spans[j].bytes;
                }
            }
        }
        if (!release(p.io))
            error = Error::uncertain;
        else if (error != Error::uncertain && result != Error::none)
            error = result;
        // A ticket is identified by the backend and generation, never by
        // our slot's address. Keep active slots dense across out-of-order
        // completions so refilling a deep queue takes constant time.
        --active;
        if (&p != &pending[active])
            p = pending[active];
        pending[active] = {};
    }
};

/** Synchronous adapter; all paths use the same persistent request state. */
template <bool Write, typename Span>
Error range_pipeline(const Device& device, const Span* spans, unsigned count, void* scratch,
                     size_t capacity, unsigned depth, const WriteOwner* owner,
                     void (*copy)(void*, const void*, size_t), Service service) {
    RangeWindow<Write, Span> window(device, spans, count, scratch, capacity, depth, owner, copy,
                                    service);
    return window.finish();
}
}
