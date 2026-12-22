// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stdint.h>
#include <stddef.h>

namespace kernel::thread {
struct Thread;
}

namespace kernel::user::workload {
struct Controller;
struct ResidentSet;

/// Memory classes may overlap. IPC and wired bytes are subsets of current.
/// Physical frame charges belong to backing, never to individual aliases.
enum Charge : unsigned { ordinary = 0, wired = 1, ipc = 2, cached = 4 };

/// Charge an entire run once, granting one lifetime reference per owner.
/// release_memory must return the same number of bytes and references in total.
bool reserve_memory(Controller*, size_t bytes, unsigned kind, size_t refs = 1);
void release_memory(Controller*, size_t bytes, unsigned kind, size_t refs = 1);

/// Nonpageable storage owned by a provider. The driver, never a recipient
/// of a mapped view, funds DMA or host render backing until actual retirement.
/// Bind and resize under the provider's admission lock. A timeout does not
/// retire a reservation. A failed resize preserves the old byte count.
class Reservation {
    Controller* owner_ = nullptr;
    size_t bytes_ = 0;
    unsigned kind_ = 0;

public:
    Reservation() = default;
    Reservation(const Reservation&) = delete;
    Reservation& operator=(const Reservation&) = delete;
    bool acquire(Controller*, size_t bytes, unsigned kind);
    bool resize(size_t bytes);

    size_t bytes() const {
        return bytes_;
    }

    void retire();
};

void wire_memory(Controller*, size_t bytes, bool add = true);
void compressed_memory(Controller*, size_t bytes, bool add);
bool above_high(Controller*);
bool below_low(Controller*);
bool has_room(Controller*, size_t bytes);
ResidentSet* resident_set(Controller*);
/// Select one resident owner in this account's subtree. Returns a pin,
/// released with release_controller after the scan. Never holds a VM lock.
Controller* reclaim_target(Controller*);
/// Return the tightest account refusing this fault. Borrows the leaf pin.
Controller* pressure_scope(Controller*, size_t bytes);

/// Budget requests coalesce per application. The pager receives one reference.
size_t pending_pressure();
Controller* next_pressure();
void request_pressure(Controller*);
void drain_retired();
/// Object owners may outlive the application. Each admitted owner holds a
/// reference until the resource is retired. A null pointer has no controls.
void retain_controller(Controller*);
void release_controller(Controller*);
Controller* current_controller();

/// Lend an existing object pin to a synchronous backend operation. This scope
/// belongs to the current thread, so scheduling and migration preserve it.
class IoScope {
    thread::Thread* task_ = nullptr;
    Controller* previous_ = nullptr;

public:
    explicit IoScope(Controller*);
    ~IoScope();
    IoScope(const IoScope&) = delete;
    IoScope& operator=(const IoScope&) = delete;
};

Controller* io_owner();
uint64_t io_identity(Controller*);
unsigned io_weight(Controller*);
void submit_io(Controller*, bool write, uint64_t bytes);
bool pressure_due(Controller*, uint64_t now);
void revisit(Controller*, uint64_t now, bool progress);

/// Thread creation reserves one slot before any user task can start.
/// Roll back a failed construction or release after off-stack retirement.
bool take_task(Controller*);
void drop_task(Controller*);

/// Private CPU grant for one running thread. Only the local CPU touches
/// this state, with interrupts masked. Times are monotonic nanoseconds.
struct CpuSlice {
    Controller* owner = nullptr;
    uint64_t accounted = 0;
    uint64_t granted = 0, period_end = 0, application_end = 0, expires = UINT64_MAX;
};

void bind_cpu(thread::Thread&, Controller*);
void leave_cpu(thread::Thread&);
/// Called on the last return to user mode with interrupts disabled.
/// Returns the absolute replenishment deadline or zero if admitted.
uint64_t admit_cpu(thread::Thread&);
void throttle_cpu(thread::Thread&, uint64_t deadline);
}
