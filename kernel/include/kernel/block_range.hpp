#pragma once
#include <kernel/block_device.hpp>

namespace kernel::block::detail {
/** One completion-driven window for reads and writes. Tickets own driver
 * staging; the single gather/scatter buffer is used only before submission or
 * after definitive completion. A failed request stops admission and drains all
 * accepted work. No uncertain write is replayed. */
template <bool Write, typename Span>
Error range_pipeline(const Device& device, const Span* spans, unsigned count, void* scratch,
                     size_t capacity, unsigned depth, const WriteOwner* owner,
                     void (*copy)(void*, const void*, size_t), Service service) {
    const auto sector = device.geometry.sector_bytes;
    if (!spans || !count || count > read_span_limit || !scratch || !capacity ||
        capacity > range_scratch_limit || !depth || depth > read_depth_limit || !sector ||
        (Write && !copy))
        return Error::invalid;
    const auto maximum = uint64_t(device.geometry.max_sectors) * sector;
    const auto admitted = maximum < capacity ? size_t(maximum) : capacity;
    const auto limit = service == Service::writeback && admitted > Queue::reserve_bytes
                           ? Queue::reserve_bytes
                           : admitted;
    for (unsigned i = 0; i < count; ++i) {
        const auto& s = spans[i];
        if (!s.data || !s.bytes || s.bytes > limit || s.offset % sector || s.bytes % sector ||
            s.bytes > UINT64_MAX - s.offset || s.offset / sector >= device.geometry.sectors ||
            s.bytes / sector > device.geometry.sectors - s.offset / sector)
            return Error::range;
    }

    struct Pending {
        Io io;
        unsigned first = 0, end = 0;
        size_t bytes = 0;
        bool live = false;
    } pending[read_depth_limit];

    auto bytes_copy = [&](void* out, const void* in, size_t bytes) {
        if (copy)
            copy(out, in, bytes);
        else
            for (size_t i = 0; i < bytes; ++i)
                static_cast<unsigned char*>(out)[i] = static_cast<const unsigned char*>(in)[i];
    };
    unsigned cursor = 0, active = 0;
    bool submitted = false;
    Error error = Error::none;
    auto complete = [&](Pending& p) {
        Error result;
        if constexpr (Write) {
            result = wait(p.io);
        } else {
            const bool direct = p.end == p.first + 1;
            result = wait(p.io, direct ? spans[p.first].data : scratch, p.bytes);
            if (result == Error::none && !direct) {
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
    };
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
                auto* out = static_cast<unsigned char*>(scratch);
                for (unsigned j = p.first; j < p.end; ++j) {
                    bytes_copy(out, spans[j].data, spans[j].bytes);
                    out += spans[j].bytes;
                }
            }
            auto result =
                submit(device,
                       {Write ? Operation::write : Operation::read, spans[p.first].offset / sector,
                        uint32_t(p.bytes / sector), p.bytes, service},
                       Write ? scratch : nullptr, p.io, owner);
            // Bulk requests use ordinary credits. A fully refused window may
            // borrow one prepaid progress slot; no accepted work is resubmitted.
            if ((result == Error::busy || result == Error::no_memory) && !active &&
                service == Service::ordinary && spans[p.first].bytes <= Queue::reserve_bytes) {
                // Reserved progress remains 64 KiB even when ordinary commands
                // negotiate a larger payload. Split only the unsubmitted suffix.
                const auto reserved_limit =
                    limit < Queue::reserve_bytes ? limit : Queue::reserve_bytes;
                p.end = p.first + 1;
                p.bytes = spans[p.first].bytes;
                while (p.end < count && spans[p.end].offset == spans[p.first].offset + p.bytes &&
                       spans[p.end].bytes <= reserved_limit - p.bytes)
                    p.bytes += spans[p.end++].bytes;
                if constexpr (Write) {
                    auto* out = static_cast<unsigned char*>(scratch);
                    for (unsigned j = p.first; j < p.end; ++j) {
                        bytes_copy(out, spans[j].data, spans[j].bytes);
                        out += spans[j].bytes;
                    }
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
                error = result;
                break;
            }
            p.live = true;
            ++active;
            submitted = true;
            cursor = p.end;
        }
        if (error != Error::none) {
            for (auto& p : pending)
                if (p.live)
                    complete(p);
            break;
        }
        if (!active)
            continue;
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
                if (state == Lifecycle::State::complete || state == Lifecycle::State::quarantined) {
                    complete(p);
                    retired = true;
                    break; // Refill immediately, before waiting for the rest.
                }
            }
        if (error != Error::none || retired)
            continue;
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
    return Write && submitted && (error == Error::busy || error == Error::no_memory) ? Error::io
                                                                                     : error;
}
}
