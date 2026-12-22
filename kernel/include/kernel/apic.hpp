// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/cpu.hpp>

namespace kernel::apic {
constexpr uint8_t timer_vector = 0xe0, call_vector = 0xe1, tlb_vector = 0xe2;
constexpr uint8_t test_vector = 0xe3, error_vector = 0xfe, spurious_vector = 0xff;
bool prepare();          // BSP, IF clear: map register window, quarantine legacy PIC.
bool initialize_local(); // Each CPU; consumes its own capability/ACPI record.
// Common failure evidence for the local and I/O APIC MMIO windows.
void report_mapping_failure(const char* controller, uint64_t address);
uint32_t read(unsigned offset);
void write(unsigned offset, uint32_t value);
bool send(x86::ApicId destination, uint32_t command);
bool dispatch(x86::InterruptFrame& frame); // Core owns EOI, including strays.
bool self_test();
bool pending(uint8_t vector);
}
