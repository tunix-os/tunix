#include <kernel/block_device.hpp>

namespace kernel::block {
Error write_scattered(const Device& device, const WriteSpan* spans, unsigned count, void* scratch,
                      size_t capacity, unsigned depth, const WriteOwner* owner,
                      void (*copy)(void*, const void*, size_t)) {
    const auto sector = device.geometry.sector_bytes;
    if (!spans || !count || count > read_span_limit || !scratch || !copy || !capacity ||
        capacity > 65536 || !depth || depth > read_depth_limit || !sector || !owner)
        return Error::invalid;
    const auto maximum = uint64_t(device.geometry.max_sectors) * sector;
    const auto limit = maximum < capacity ? size_t(maximum) : capacity;
    for (unsigned i = 0; i < count; ++i) {
        const auto& s = spans[i];
        if (!s.data || !s.bytes || s.bytes > limit || s.offset % sector || s.bytes % sector ||
            s.bytes > UINT64_MAX - s.offset || s.offset / sector >= device.geometry.sectors ||
            s.bytes / sector > device.geometry.sectors - s.offset / sector)
            return Error::range;
    }
    unsigned cursor = 0;
    bool submitted = false;
    while (cursor < count) {
        Io pending[read_depth_limit]{};
        unsigned accepted = 0;
        Error error = Error::none;
        while (accepted < depth && cursor < count) {
            const unsigned first = cursor;
            unsigned end = first + 1;
            size_t bytes = spans[first].bytes;
            while (end < count && spans[end].offset == spans[first].offset + bytes &&
                   spans[end].bytes <= limit - bytes)
                bytes += spans[end++].bytes;
            auto* out = static_cast<unsigned char*>(scratch);
            for (unsigned i = first; i < end; ++i) {
                copy(out, spans[i].data, spans[i].bytes);
                out += spans[i].bytes;
            }
            error = submit(device,
                           {Operation::write, spans[first].offset / sector,
                            uint32_t(bytes / sector), bytes, Service::writeback},
                           scratch, pending[accepted], owner);
            if (error != Error::none)
                break;
            // submit snapshots payload; scratch can be reused while these tickets
            // retain driver-owned DMA buffers. Never advance past a refused span.
            cursor = end;
            ++accepted;
            submitted = true;
        }
        const bool retry = accepted && (error == Error::busy || error == Error::no_memory);
        if (retry)
            error = Error::none;
        for (unsigned i = 0; i < accepted; ++i) {
            const auto result = wait(pending[i]);
            if (!release(pending[i]))
                error = Error::uncertain;
            else if (error != Error::uncertain && result != Error::none)
                error = result;
        }
        if (error != Error::none)
            return submitted && (error == Error::busy || error == Error::no_memory) ? Error::io
                                                                                    : error;
    }
    return Error::none;
}
}
