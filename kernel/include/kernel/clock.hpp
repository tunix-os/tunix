#pragma once
#include <stdint.h>
namespace kernel::clock {
struct Scale {
    uint64_t multiplier = 0;
    bool initialize(uint64_t hz) {
        if (hz < 100000 || hz > 100000000000ull) return false;
        multiplier = (1000000000ull << 24) / hz; return multiplier != 0;
    }
    uint64_t ns(uint64_t ticks) const { return (static_cast<unsigned __int128>(ticks) * multiplier) >> 24; }
};
bool initialize(); // BSP, IF clear; establishes a continuously running reference.
bool initialize_local(); // Calibrate a CPU's LAPIC and qualify its TSC epoch.
uint64_t now();
uint64_t reference_now();
uint64_t tsc();
void delay(uint64_t ns); // Bounded reference-counter polling, boot/control paths.
void arm_event(uint64_t deadline); // Owner CPU, IF clear; timer core only.
void disarm_event();
uint64_t maintenance_deadline();
volatile uint64_t* hpet_registers();
uint64_t hpet_frequency();
}
