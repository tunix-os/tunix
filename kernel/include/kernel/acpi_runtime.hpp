// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stddef.h>
#include <stdint.h>

namespace kernel::pci {
struct Address;
}

namespace kernel::acpi {
// Kernel callers only, ordinary thread context. The copied namespace inventory
// remains separate from this boot-owned interpreter. No userspace AML API.
// Bracket compound AML queries against remapper pause. Pair only successful entry.
bool begin_evaluation();
void end_evaluation();
bool evaluate_integer(const char* path, uint64_t& value);
bool runtime_ready();
bool runtime_self_test();
bool runtime_memory_self_test();
void reject_hardware_access();
bool track_firmware_view(void* pointer, uint64_t physical, size_t bytes);
void untrack_firmware_view(void* pointer, size_t bytes);
bool synchronize_runtime_interrupts();
bool initialize_runtime_events();
bool finalize_runtime_events();
// Boot control-plane remapper transaction. Pauses delivery/evaluation only;
// it makes no claim that firmware devices or DMA are quiescent.
bool pause_runtime_delivery();
bool resume_runtime_delivery();
/// During a reviewed boot handoff with AML drained, take one PCI function.
/// Existing AML handles lose access and future opens are refused.
bool handoff_pci_configuration(pci::Address, uint64_t owner, bool& from_firmware);
bool close_evaluation_admission();
void open_evaluation_admission();

// Internal lifecycle. Start before uACPI initialization; stop only after its
// interrupts/callbacks have drained and state_reset has released every work item.
bool start_runtime_work();
void stop_runtime_work();
uint64_t runtime_work_pending();
bool runtime_work_self_test();
}
