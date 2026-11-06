#include <kernel/block_device.hpp>

namespace kernel::block {
Error read_scattered(const Device& device, const ReadSpan* spans, unsigned count, void* scratch,
                     size_t capacity, unsigned depth, const WriteOwner* owner,
                     void (*copy)(void*, const void*, size_t), Service service) {
    const auto sector = device.geometry.sector_bytes;
    if (!spans || !count || count > read_span_limit || !scratch || !capacity || capacity > 65536 ||
        !depth || depth > read_depth_limit || !sector)
        return Error::invalid;
    const auto maximum = uint64_t(device.geometry.max_sectors) * sector;
    const auto limit = maximum < capacity ? size_t(maximum) : capacity;
    for (unsigned i = 0; i < count; ++i) {
        const auto& span = spans[i];
        if (!span.data || !span.bytes || span.bytes > limit || span.bytes % sector ||
            span.offset % sector || span.bytes > UINT64_MAX - span.offset ||
            span.offset / sector >= device.geometry.sectors ||
            span.bytes / sector > device.geometry.sectors - span.offset / sector)
            return Error::range;
    }

    struct Pending {
        Io io;
        unsigned first = 0, end = 0;
        size_t bytes = 0;
    } pending[read_depth_limit];

    unsigned cursor = 0;
    while (cursor < count) {
        unsigned accepted = 0;
        Error error = Error::none;
        for (; accepted < depth && cursor < count; ++accepted) {
            auto& p = pending[accepted];
            p = {};
            p.first = cursor;
            p.bytes = spans[cursor++].bytes;
            while (cursor < count && spans[cursor].offset == spans[p.first].offset + p.bytes &&
                   spans[cursor].bytes <= limit - p.bytes)
                p.bytes += spans[cursor++].bytes;
            p.end = cursor;
            error = submit(device,
                           {Operation::read, spans[p.first].offset / sector,
                            uint32_t(p.bytes / sector), p.bytes, service},
                           nullptr, p.io, owner);
            if (error != Error::none)
                break;
        }
        // Accepted operations must retire even if a later submit was refused.
        // Never reuse a destination/scratch buffer while a backend can copy to it.
        for (unsigned i = 0; i < accepted; ++i) {
            auto& p = pending[i];
            const bool direct = p.end == p.first + 1;
            const auto completed = wait(p.io, direct ? spans[p.first].data : scratch, p.bytes);
            if (!release(p.io))
                error = Error::uncertain;
            else if (error != Error::uncertain && completed != Error::none)
                error = completed;
            if (completed == Error::none && !direct) {
                auto* source = static_cast<const unsigned char*>(scratch);
                for (unsigned j = p.first; j < p.end; ++j) {
                    auto* target = static_cast<unsigned char*>(spans[j].data);
                    if (copy)
                        copy(target, source, spans[j].bytes);
                    else
                        for (size_t byte = 0; byte < spans[j].bytes; ++byte)
                            target[byte] = source[byte];
                    source += spans[j].bytes;
                }
            }
        }
        if (error != Error::none)
            return error;
    }
    return Error::none;
}
}
