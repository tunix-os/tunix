// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/device_contract.hpp>

namespace kernel::device {
bool Range::from_size(uint64_t begin, uint64_t size, Range& output) {
    if (!size || size > UINT64_MAX - begin) {
        return false;
    }
    output = {begin, begin + size};
    return true;
}

bool Range::contains(const Range& other) const {
    return begin < end && other.begin < other.end && begin <= other.begin && other.end <= end;
}

bool Range::overlaps(const Range& other) const {
    return begin < end && other.begin < other.end && begin < other.end && other.begin < end;
}

bool Bytes::little_endian(size_t offset, unsigned width, uint64_t& output) const {
    if (!data || (width != 1 && width != 2 && width != 4 && width != 8) || offset > size ||
        width > size - offset) {
        return false;
    }
    uint64_t value = 0;
    for (unsigned i = 0; i < width; ++i) {
        value |= uint64_t(data[offset + i]) << (8 * i);
    }
    output = value;
    return true;
}

bool RecordCursor::take(size_t length, Bytes& output) {
    if (!bytes_.data || !length || length > remaining()) {
        return false;
    }
    output = {bytes_.data + position_, length};
    position_ += length;
    return true;
}

Lifecycle::Lifecycle(Stamp initial) : stamp_(initial) {
    if (!initial.generation || !initial.serial) {
        phase_ = Phase::failed;
    }
}

bool Lifecycle::admits(Work work) const {
    switch (work) {
    case Work::setup:
        return phase_ == Phase::preparing;
    case Work::activation:
        return phase_ == Phase::activating;
    case Work::active:
        return phase_ == Phase::active;
    case Work::retirement:
        return phase_ == Phase::revoking;
    }
    return false;
}

bool Lifecycle::enroll(Pending& operation, Work work) {
    if (operation.owner_ || !admits(work) || pending_ == UINT64_MAX) {
        return false;
    }
    operation.owner_ = this;
    operation.stamp_ = stamp_;
    operation.work_ = work;
    ++pending_;
    if (work == Work::retirement) {
        // New cleanup work may invalidate an earlier certificate. Collect the
        // final retirement evidence only after the full command batch drains.
        evidence_ = 0;
    }
    return true;
}

bool Lifecycle::may_publish(const Pending& operation) const {
    return operation.owner_ == this && operation.stamp_ == stamp_ && admits(operation.work_);
}

bool Lifecycle::finish(Pending& operation) {
    if (operation.owner_ != this || !pending_) {
        return false;
    }
    operation.owner_ = nullptr;
    --pending_;
    return true;
}

bool Lifecycle::publish_hardware(const Pending& operation) {
    if (!may_publish(operation)) {
        return false;
    }
    hardware_published_ = true;
    return true;
}

bool Lifecycle::advance(Phase phase, Stamp& output) {
    if (stamp_.serial == UINT64_MAX) {
        phase_ = Phase::failed;
        return false;
    }
    ++stamp_.serial;
    phase_ = phase;
    evidence_ = 0;
    output = stamp_;
    return true;
}

bool Lifecycle::begin_activation(Stamp& output) {
    if (phase_ != Phase::preparing || pending_) {
        return false;
    }
    return advance(Phase::activating, output);
}

bool Lifecycle::activate(Stamp transaction, uint32_t evidence) {
    if (phase_ != Phase::activating || transaction != stamp_ || pending_ ||
        evidence != activation_required || !hardware_published_) {
        return false;
    }
    phase_ = Phase::active;
    return true;
}

bool Lifecycle::revoke(Stamp& output) {
    switch (phase_) {
    case Phase::preparing:
    case Phase::activating:
    case Phase::active:
        return advance(Phase::revoking, output);
    case Phase::revoking:
    case Phase::quarantined:
    case Phase::retired:
        output = stamp_;
        return true;
    case Phase::failed:
        return false;
    }
    return false;
}

bool Lifecycle::record_retirement(Stamp transaction, uint32_t evidence) {
    if (phase_ != Phase::revoking || transaction != stamp_ || pending_ ||
        (evidence & ~retirement_known)) {
        return false;
    }
    evidence_ |= evidence;
    return true;
}

bool Lifecycle::retire(Stamp transaction) {
    const auto required = hardware_published_ ? hardware_retirement : software_retirement;
    if (phase_ != Phase::revoking || transaction != stamp_ || pending_ ||
        (evidence_ & required) != required) {
        return false;
    }
    phase_ = Phase::retired;
    return true;
}

bool Lifecycle::quarantine(Stamp transaction) {
    if (phase_ != Phase::revoking || transaction != stamp_ || pending_ ||
        (hardware_published_ && !(evidence_ & requesters_blocked))) {
        return false;
    }
    phase_ = Phase::quarantined;
    return true;
}

bool Lifecycle::recover(Stamp& output) {
    if (phase_ != Phase::quarantined || pending_) {
        return false;
    }
    return advance(Phase::revoking, output);
}

bool Lifecycle::containment_failed(Stamp transaction) {
    if (transaction != stamp_ || (phase_ != Phase::revoking && phase_ != Phase::quarantined)) {
        return false;
    }
    phase_ = Phase::failed;
    return true;
}

bool Lifecycle::reusable() const {
    return reclaimable() && (!hardware_published_ || (evidence_ & device_reusable));
}
}
