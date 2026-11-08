#pragma once
#include <kernel/block_device.hpp>

namespace kernel::block::detail {
/** Persistent completion-driven read/write window. The owner retains Device,
 * spans, destination/source storage, scratch and WriteOwner through finish().
 * advance(false) submits/reaps available work without waiting for device I/O;
 * finish drains every accepted ticket, including after admission failure.
 * Single caller at a time; no lock or worker ownership crosses calls. Scratch
 * is temporary gather/scatter space: submit snapshots writes into driver storage,
 * so accepted requests never borrow this buffer between calls. The enclosing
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
                void (*copier)(void*, const void*, size_t), Service kind, bool reserve = true)
        : device(d), spans(s), count(n), scratch(buffer), capacity(bytes), depth(concurrency),
          owner(authority), copy(copier), service(kind), allow_reserve(reserve) {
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
                unsigned slot = 0;
                while (pending[slot].live)
                    ++slot;
                auto& p = pending[slot];
                p.first = cursor;
                p.end = cursor + 1;
                p.bytes = spans[cursor].bytes;
                while (p.end < count && spans[p.end].offset == spans[p.first].offset + p.bytes &&
                       spans[p.end].bytes <= limit - p.bytes)
                    p.bytes += spans[p.end++].bytes;
                if constexpr (Write) {
                    gather(p);
                }
                auto result = submit(device,
                                     {Write ? Operation::write : Operation::read,
                                      spans[p.first].offset / sector, uint32_t(p.bytes / sector),
                                      p.bytes, service},
                                     Write ? scratch : nullptr, p.io, owner);
                // Bulk requests use ordinary credits. A fully refused window may
                // borrow one prepaid progress slot; no accepted work is resubmitted.
                if (allow_reserve && (result == Error::busy || result == Error::no_memory) &&
                    !active && service == Service::ordinary &&
                    spans[p.first].bytes <= Queue::reserve_bytes) {
                    // Reserved progress remains 64 KiB even when ordinary commands
                    // negotiate a larger payload. Split only the unsubmitted suffix.
                    const auto reserved_limit =
                        limit < Queue::reserve_bytes ? limit : Queue::reserve_bytes;
                    p.end = p.first + 1;
                    p.bytes = spans[p.first].bytes;
                    while (p.end < count &&
                           spans[p.end].offset == spans[p.first].offset + p.bytes &&
                           spans[p.end].bytes <= reserved_limit - p.bytes)
                        p.bytes += spans[p.end++].bytes;
                    if constexpr (Write) {
                        gather(p);
                    }
                    result = submit(device,
                                    {Write ? Operation::write : Operation::read,
                                     spans[p.first].offset / sector, uint32_t(p.bytes / sector),
                                     p.bytes, Service::writeback},
                                    Write ? scratch : nullptr, p.io, owner);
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
                p.live = true;
                ++active;
                submitted = true;
                cursor = p.end;
            }
            if (error != Error::none) {
                if (blocking)
                    for (auto& p : pending)
                        if (p.live)
                            complete(p);
                return;
            }
            if (!active)
                continue;
            if (!collect)
                return;
            bool retired = false, contention = false;
            if (observable)
                for (auto& p : pending) {
                    if (!p.live)
                        continue;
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
                for (auto& p : pending)
                    if (p.live) {
                        complete(p);
                        break;
                    }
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
    unsigned sector = 0;
    size_t limit = 0;

    struct Pending {
        Io io;
        unsigned first = 0, end = 0;
        size_t bytes = 0;
        bool live = false;
    } pending[read_depth_limit];

    unsigned cursor = 0; ///< First unsubmitted span; accepted work never rewinds this cursor.
    unsigned active = 0; ///< Number of live Pending slots, not device execution depth.
    bool submitted = false, discard_read = false;
    Error error = Error::none;

    Error validate() {
        sector = device.geometry.sector_bytes;
        if (!spans || !count || count > read_span_limit || !scratch || !capacity ||
            capacity > range_scratch_limit || !depth || depth > read_depth_limit || !sector ||
            (Write && !copy))
            return Error::invalid;
        const auto maximum = uint64_t(device.geometry.max_sectors) * sector;
        const auto admitted = maximum < capacity ? size_t(maximum) : capacity;
        limit = service == Service::writeback && admitted > Queue::reserve_bytes
                    ? Queue::reserve_bytes
                    : admitted;
        for (unsigned i = 0; i < count; ++i) {
            const auto& s = spans[i];
            if (!s.data || !s.bytes || s.bytes > limit || s.offset % sector || s.bytes % sector ||
                s.bytes > UINT64_MAX - s.offset || s.offset / sector >= device.geometry.sectors ||
                s.bytes / sector > device.geometry.sectors - s.offset / sector)
                return Error::range;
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

    // Shared by ordinary and reserved submissions. Only the refused suffix may
    // be regrouped; accepted payloads already belong to driver-owned staging.
    void gather(const Pending& p) {
        auto* out = static_cast<unsigned char*>(scratch);
        for (unsigned j = p.first; j < p.end; ++j) {
            bytes_copy(out, spans[j].data, spans[j].bytes);
            out += spans[j].bytes;
        }
    }

    void complete(Pending& p) {
        Error result;
        if constexpr (Write) {
            result = wait(p.io);
        } else {
            const bool direct = !discard_read && p.end == p.first + 1;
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
        p.live = false;
        --active;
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
