// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/cpu.hpp>
#include <kernel/cpu_bitmap.hpp>

namespace kernel::smp {
using Function = void (*)(void*);
bool initialize();
uint32_t online_count();
// Synchronous process-context RPC, serialized per destination. Callback runs
// with IF clear, must be bounded and cannot block/allocate/call another CPU.
// Caller must hold no spinlock or preemption exclusion. Prior IF restored;
// the implementation pins the caller while temporarily enabling interrupts.
bool call(x86::CpuId target, Function function, void* context);
// Boot-only TSC qualification. Return an enclosing sender bracket and one
// remote timestamp. Both sides bound their handshake without relying on a
// common clock epoch. The caller applies frequency, order and precision gates.
bool sample_tsc(x86::CpuId target, uint64_t limit, uint64_t& before, uint64_t& remote,
                uint64_t& after);
// No page-table locks held. Pins its sender and services incoming IPIs while
// waiting; supports simultaneous senders. The default invalidates the full CR3.
void shootdown(const uintptr_t* addresses = nullptr, size_t length = 0, bool full = true,
               const x86::CpuBitmap* active = nullptr);
uint64_t shootdown_count();
uint64_t shootdown_targets();
bool self_test();
}
