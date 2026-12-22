// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stddef.h>
#include <stdint.h>

namespace kernel::device {

/// Pure helpers: no allocation, MMIO, user copies or implicit synchronization.
struct Range {
    uint64_t begin = 0, end = 0;
    static bool from_size(uint64_t begin, uint64_t size, Range& output);
    bool contains(const Range& other) const;
    bool overlaps(const Range& other) const;
};

/// Stable, validated RAM backing only. Firmware readers must copy first; these
/// byte helpers are not MMIO accessors and do not validate raw user pointers.
struct Bytes {
    const uint8_t* data = nullptr;
    size_t size = 0;
    bool little_endian(size_t offset, unsigned width, uint64_t& output) const;
};

/// Table-specific parsers supply a decoded record length. Failed extraction does
/// not advance the cursor or alter output; zero-length records cannot loop.
class RecordCursor {
public:
    explicit RecordCursor(Bytes bytes) : bytes_(bytes) {}

    bool take(size_t length, Bytes& output);

    size_t remaining() const {
        return bytes_.size - position_;
    }

private:
    Bytes bytes_;
    size_t position_ = 0;
};

struct Stamp {
    uint64_t generation = 0;
    uint64_t serial = 0;
    bool operator==(const Stamp&) const = default;
};

enum class Phase { preparing, activating, active, revoking, quarantined, retired, failed };
enum class Work { setup, activation, active, retirement };

enum Activation : uint32_t {
    exclusive_owner = 1u << 0,
    resources_reserved = 1u << 1,
    device_quiescent = 1u << 2,
    dma_ready = 1u << 3,
    interrupts_ready = 1u << 4,
    cpu_regions_enrolled = 1u << 5,
    cleanup_reserved = 1u << 6,
};

constexpr uint32_t activation_required = exclusive_owner | resources_reserved | device_quiescent |
                                         dma_ready | interrupts_ready | cpu_regions_enrolled |
                                         cleanup_reserved;

enum Retirement : uint32_t {
    cpu_access_retired = 1u << 0,
    irq_references_retired = 1u << 1,
    requesters_blocked = 1u << 2,
    translations_retired = 1u << 3,
    dma_drained = 1u << 4,
    device_reusable = 1u << 5,
};

constexpr uint32_t software_retirement = cpu_access_retired | irq_references_retired;
constexpr uint32_t hardware_retirement =
    software_retirement | requesters_blocked | translations_retired | dma_drained;
constexpr uint32_t retirement_known = hardware_retirement | device_reusable;

class Lifecycle;

/// Adapter-owned storage must outlive enrollment; its owning grant/resource pins
/// last until finish(). Neither destruction nor a timeout silently finishes work.
class Pending {
public:
    Pending() = default;
    Pending(const Pending&) = delete;
    Pending& operator=(const Pending&) = delete;

    bool enrolled() const {
        return owner_ != nullptr;
    }

private:
    friend class Lifecycle;
    Lifecycle* owner_ = nullptr;
    Stamp stamp_{};
    Work work_ = Work::setup;
};

/// Serialized by the owning grant's short state lock. Evidence is trusted kernel
/// adapter input, never a user request or an assertion supplied by a driver.
/// An adapter must enroll *every* asynchronous hardware publication/completion,
/// including activation, so revoke cannot outrun a late command.
class Lifecycle {
public:
    explicit Lifecycle(Stamp initial);
    Lifecycle(const Lifecycle&) = delete;
    Lifecycle& operator=(const Lifecycle&) = delete;

    Phase phase() const {
        return phase_;
    }

    Stamp stamp() const {
        return stamp_;
    }

    uint64_t pending() const {
        return pending_;
    }

    bool hardware_published() const {
        return hardware_published_;
    }

    uint32_t evidence() const {
        return evidence_;
    }

    bool reclaimable() const {
        return phase_ == Phase::retired;
    }

    bool reusable() const;

    bool enroll(Pending& operation, Work work);
    bool may_publish(const Pending& operation) const;
    bool finish(Pending& operation);
    /// Call before the first hardware-visible write, while enrolled.
    bool publish_hardware(const Pending& operation);
    bool begin_activation(Stamp& output);
    bool activate(Stamp transaction, uint32_t evidence);
    /// Repeated revoke keeps its transaction identity, including quarantine.
    bool revoke(Stamp& output);
    bool record_retirement(Stamp transaction, uint32_t evidence);
    bool retire(Stamp transaction);
    bool quarantine(Stamp transaction);
    bool recover(Stamp& output);
    bool containment_failed(Stamp transaction);

private:
    bool admits(Work work) const;
    bool advance(Phase phase, Stamp& output);
    Stamp stamp_;
    Phase phase_ = Phase::preparing;
    uint64_t pending_ = 0;
    uint32_t evidence_ = 0;
    bool hardware_published_ = false;
};
}
