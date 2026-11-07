#include <kernel/block_range.hpp>

namespace kernel::block {
Error read_scattered(const Device& device, const ReadSpan* spans, unsigned count, void* scratch,
                     size_t capacity, unsigned depth, const WriteOwner* owner,
                     void (*copy)(void*, const void*, size_t), Service service) {
    return detail::range_pipeline<false>(device, spans, count, scratch, capacity, depth, owner,
                                         copy, service);
}
}
