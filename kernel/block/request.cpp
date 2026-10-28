#include <kernel/block.hpp>

namespace kernel::block {
Error validate(const Geometry& geometry, const Request& request) {
    if ((request.service != Service::ordinary && request.service != Service::writeback) ||
        (request.service == Service::writeback && request.bytes > Queue::reserve_bytes))
        return Error::invalid;
    if (!geometry.sectors || !geometry.max_sectors ||
        (geometry.sector_bytes != 512 && geometry.sector_bytes != 4096))
        return Error::invalid;
    if (request.operation == Operation::flush) {
        if (request.lba || request.sectors || request.bytes)
            return Error::invalid;
        return geometry.flush ? Error::none : Error::unsupported;
    }
    if (request.operation != Operation::read && request.operation != Operation::write)
        return Error::invalid;
    if (!request.sectors || request.sectors > geometry.max_sectors ||
        request.bytes != uint64_t(request.sectors) * geometry.sector_bytes)
        return Error::invalid;
    if (request.lba >= geometry.sectors || request.sectors > geometry.sectors - request.lba)
        return Error::range;
    if (request.operation == Operation::write && !geometry.writable)
        return Error::read_only;
    return Error::none;
}

bool Lifecycle::live(uint64_t generation) const {
    return generation && generation == generation_ && state_ != State::idle;
}

bool Lifecycle::enqueue(uint64_t& generation) {
    if (state_ != State::idle || generation_ == UINT64_MAX)
        return false;
    generation = ++generation_;
    state_ = State::queued;
    result_ = Error::none;
    return true;
}

bool Lifecycle::publish(uint64_t generation) {
    if (!live(generation) || state_ != State::queued)
        return false;
    state_ = State::active;
    return true;
}

bool Lifecycle::cancel(uint64_t generation) {
    if (!live(generation) || state_ != State::queued)
        return false;
    state_ = State::complete;
    result_ = Error::cancelled;
    return true;
}

bool Lifecycle::quarantine(uint64_t generation) {
    if (!live(generation) || state_ != State::active)
        return false;
    state_ = State::quarantined;
    result_ = Error::uncertain;
    return true;
}

bool Lifecycle::finish(uint64_t generation, Error result) {
    if (!live(generation) || state_ != State::active ||
        (result != Error::none && result != Error::io))
        return false;
    state_ = State::complete;
    result_ = result;
    return true;
}

bool Lifecycle::retire(uint64_t generation) {
    if (!live(generation) || state_ != State::quarantined)
        return false;
    state_ = State::complete; // Retired DMA does not establish a write's outcome.
    return true;
}

bool Lifecycle::release(uint64_t generation) {
    if (!live(generation) || state_ != State::complete)
        return false;
    state_ = State::idle;
    return true;
}
}
