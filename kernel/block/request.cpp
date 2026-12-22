// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/block.hpp>

namespace kernel::block {
Error validate(const Geometry& geometry, const Request& request) {
    if (!request.weight || request.weight > 10000)
        return Error::invalid;
    if ((request.service != Service::ordinary && request.service != Service::writeback) ||
        (request.service == Service::writeback && request.bytes > Queue::reserve_bytes))
        return Error::invalid;
    if (!geometry.sectors || !geometry.max_sectors ||
        !block::supported_sector_bytes(geometry.sector_bytes))
        return Error::invalid;
    if (request.fua) {
        if (request.operation != Operation::write)
            return Error::invalid;
        if (geometry.persistence != WritePersistence::fua)
            return Error::unsupported;
    }
    // Flush has no payload or sector range; FIFO ordering supplies its fence.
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
    // Subtraction avoids overflow in lba + sectors near the device limit.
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

// A software timeout cannot prove DMA stopped. Keep the request charged until
// the driver supplies retirement proof, rather than retrying an uncertain write.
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

namespace kernel::block {
namespace {
constexpr uint64_t exclusive = uint64_t(1) << 63, count_mask = 0xffff;
constexpr uint64_t readers = count_mask << 32, reads = count_mask << 16;
constexpr uint64_t epoch_limit = (uint64_t(1) << 47) - 1;
}

bool MediaGate::acquire_read() {
    auto old = __atomic_load_n(&state_, __ATOMIC_ACQUIRE);
    do {
        if ((old & (exclusive | count_mask)) || (old & readers) == readers)
            return false;
    } while (!__atomic_compare_exchange_n(&state_, &old, old + (uint64_t(1) << 32), false,
                                          __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE));
    return true;
}

bool MediaGate::release_read() {
    auto old = __atomic_load_n(&state_, __ATOMIC_ACQUIRE);
    do {
        if ((old & exclusive) || !(old & readers))
            return false;
    } while (!__atomic_compare_exchange_n(&state_, &old, old - (uint64_t(1) << 32), false,
                                          __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE));
    return true;
}

bool MediaGate::begin_mutation() {
    auto old = __atomic_load_n(&state_, __ATOMIC_ACQUIRE);
    do {
        if ((old & (exclusive | readers)) || (old & count_mask) == count_mask)
            return false;
    } while (!__atomic_compare_exchange_n(&state_, &old, old + 1, false, __ATOMIC_ACQ_REL,
                                          __ATOMIC_ACQUIRE));
    return true;
}

bool MediaGate::end_mutation() {
    auto old = __atomic_load_n(&state_, __ATOMIC_ACQUIRE);
    do {
        if ((old & exclusive) || !(old & count_mask))
            return false;
    } while (!__atomic_compare_exchange_n(&state_, &old, old - 1, false, __ATOMIC_ACQ_REL,
                                          __ATOMIC_ACQUIRE));
    return true;
}

bool MediaGate::begin_read_io() {
    auto old = __atomic_load_n(&state_, __ATOMIC_ACQUIRE);
    do {
        if ((old & exclusive) || (old & reads) == reads)
            return false;
    } while (!__atomic_compare_exchange_n(&state_, &old, old + (uint64_t(1) << 16), false,
                                          __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE));
    return true;
}

bool MediaGate::end_read_io() {
    auto old = __atomic_load_n(&state_, __ATOMIC_ACQUIRE);
    do {
        if ((old & exclusive) || !(old & reads))
            return false;
    } while (!__atomic_compare_exchange_n(&state_, &old, old - (uint64_t(1) << 16), false,
                                          __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE));
    return true;
}

bool MediaGate::acquire_write(uint64_t& epoch) {
    auto generation = __atomic_load_n(&generation_, __ATOMIC_ACQUIRE);
    do {
        if (generation == epoch_limit)
            return false;
    } while (!__atomic_compare_exchange_n(&generation_, &generation, generation + 1, false,
                                          __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE));
    const auto next = generation + 1;
    uint64_t empty = 0;
    if (!__atomic_compare_exchange_n(&state_, &empty, exclusive | (next << 16), false,
                                     __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return false;
    epoch = next;
    return true;
}

bool MediaGate::release_write(uint64_t epoch) {
    if (!epoch || epoch > epoch_limit)
        return false;
    auto expected = exclusive | (epoch << 16);
    return __atomic_compare_exchange_n(&state_, &expected, uint64_t(0), false, __ATOMIC_ACQ_REL,
                                       __ATOMIC_ACQUIRE);
}

bool MediaGate::begin_owned(uint64_t epoch) {
    if (!epoch || epoch > epoch_limit)
        return false;
    auto old = __atomic_load_n(&state_, __ATOMIC_ACQUIRE);
    do {
        if ((old & ~count_mask) != (exclusive | (epoch << 16)) || (old & count_mask) == count_mask)
            return false;
    } while (!__atomic_compare_exchange_n(&state_, &old, old + 1, false, __ATOMIC_ACQ_REL,
                                          __ATOMIC_ACQUIRE));
    return true;
}

bool MediaGate::end_owned(uint64_t epoch) {
    if (!epoch || epoch > epoch_limit)
        return false;
    auto old = __atomic_load_n(&state_, __ATOMIC_ACQUIRE);
    do {
        if ((old & ~count_mask) != (exclusive | (epoch << 16)) || !(old & count_mask))
            return false;
    } while (!__atomic_compare_exchange_n(&state_, &old, old - 1, false, __ATOMIC_ACQ_REL,
                                          __ATOMIC_ACQUIRE));
    return true;
}
}
