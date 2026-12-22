// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once

#include <kernel/execution_account.hpp>
#include <kernel/workload_resources.hpp>
#include <tunix/workload.h>

namespace kernel::user {
struct Process;
struct Workload;

namespace workload {
Workload& system();
Workload* create(tunix_workload_kind, Workload& parent, uint32_t uid, unsigned role = 0);
Workload* login(uint32_t uid);
bool creates_job(Workload&);
Workload* create_job(Workload&);
Workload* create_app(Workload&, uint32_t uid);
bool admits_job(Workload& current, const Workload& job);
void retain(Workload&);
void put(Workload*);
/// Publish the first direct membership and move the process out of building.
void start(Process&);

/// Move membership with a lifetime CPU snapshot. The caller serializes
/// moves with fork and task retirement, and releases the displaced pin later.
Workload* attach(Process&, Workload&, account::Usage since = {});
void finish(Process&, const account::Usage&);
void release(Process&);

Workload* replace_workload(Process&, Workload&, account::Usage);
uint64_t configure(Workload&, unsigned weight);
long enter_workload_app(Process&, uintptr_t limits = 0);
long resources(Process&, uintptr_t address);
long read_limits(Process&, uintptr_t address, tunix_workload_limits&,
                 Controller* application = nullptr);
Controller* create_controller(Workload&, const tunix_workload_limits&,
                              Controller* application = nullptr);
long control(unsigned operation, uintptr_t address);
#if TUNIX_SELF_TESTS
bool allocation_self_test();
#endif
}
}
