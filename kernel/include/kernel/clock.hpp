// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stdint.h>
#include <tunix/clock_page.hpp>

namespace kernel::clock {

// Use fixed-point integer conversion in production GPR-only code. The
// 128-bit product avoids overflow before removing the 24 fractional bits.
struct Scale {
    uint64_t multiplier = 0;

    bool initialize(uint64_t hz) {
        if (hz < 100000 || hz > 100000000000ull)
            return false;
        multiplier = (1000000000ull << 24) / hz;
        return multiplier != 0;
    }

    uint64_t ns(uint64_t ticks) const {
        return (static_cast<unsigned __int128>(ticks) * multiplier) >> 24;
    }
};

bool initialize(); // BSP, IF clear; establishes a continuously running reference.
// Boot-only UTC RTC capture.
void initialize_realtime();
void initialize_wall_time(uint64_t epoch, uint64_t origin); ///< RTC publication during BSP startup.
void set_realtime(uint64_t epoch);    ///< Replace the UTC anchor without changing monotonic time.
bool realtime(uint64_t& nanoseconds); // False when no valid wall-clock origin exists.

struct RealtimeSample {
    uint64_t wall, monotonic, generation;
};

bool realtime_sample(RealtimeSample&);
uint64_t realtime_generation();
// During serial AP startup the BSP needs only a same-CPU elapsed interval.
uint64_t startup_watchdog_ns();
using CalibrationProgress = void (*)(const char*);
bool initialize_local(
    CalibrationProgress progress = nullptr); // Calibrate a CPU's LAPIC and qualify its TSC epoch.
void finalize();                             // BSP after AP admission: validate a common TSC epoch.
bool common_tsc();
void configure_userspace(bool enabled); ///< Select fast reads; never override qualification.
const tunix::clock::Page& user_page();  ///< Permanent kernel-owned publication.
bool prepare_cpu_floors(unsigned cpus); ///< BSP before AP startup, permanent zeroed publication.
uint64_t extra_floors_physical();       ///< Dedicated boot-long pages, readonly in every user root.
uint64_t clamp_cpu_floor(unsigned cpu, uint64_t candidate); ///< Owner CPU, IF clear.
uint64_t common_tsc_frequency();

// Bounds a remote sample by the sender's timestamp bracket. Invariant TSC
// alone does not establish cross-CPU consistency.
constexpr bool valid_tsc_sample(uint64_t before, uint64_t remote, uint64_t after,
                                uint64_t maximum_round_trip) {
    return after >= before && after - before <= maximum_round_trip && remote >= before &&
           remote <= after;
}

/** Bounded boot qualification. Late but correctly ordered IPI brackets carry
 * insufficient precision and are retried; clock-order or RPC failures are fatal.
 * Every admitted sample still satisfies valid_tsc_sample's original bound. */
struct TscQualification {
    static constexpr unsigned required = 32, maximum_attempts = 128;
    unsigned attempts = 0, accepted = 0, late = 0;
    bool rejected = false;

    bool pending() const {
        return !rejected && accepted < required && attempts < maximum_attempts;
    }

    bool qualified() const {
        return !rejected && accepted == required;
    }

    void sample(bool completed, uint64_t before, uint64_t remote, uint64_t after, uint64_t limit) {
        if (!pending())
            return;
        ++attempts;
        if (!completed || after < before || remote < before || remote > after)
            rejected = true;
        else if (valid_tsc_sample(before, remote, after, limit))
            ++accepted;
        else
            ++late;
    }
};

// Nanoseconds since boot. now clamps CPU/thread-local floors across
// migration; reference_now supplies the shared reference for strict ordering.
uint64_t now();
uint64_t reference_now();
uint64_t resolution_ns(); // Clocksource granularity, not accuracy or read overhead.
uint64_t tsc();
void delay(uint64_t ns);           // Bounded reference-counter polling, boot/control paths.
void arm_event(uint64_t deadline); // Owner CPU, IF clear; timer core only.
void disarm_event();
uint64_t maintenance_deadline();
volatile uint64_t* hpet_registers();
uint64_t hpet_frequency();
}
