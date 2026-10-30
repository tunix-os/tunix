#pragma once
#include <stdint.h>

#ifndef TUNIX_DIAGNOSTIC_BOOT
#define TUNIX_DIAGNOSTIC_BOOT 0
#endif

namespace kernel::diagnostic {
#if TUNIX_DIAGNOSTIC_BOOT
void begin();
void display_ready();
void replay(); // Start an ordinary presentation thread after init launch.
// Phase names must have static lifetime. Checkpoints precede the operation.
void checkpoint(const char* phase);
void capture(const char* text);
// First fatal owns the stable message; never acquire ordinary console locks.
bool fatal(const char* component, const char* message);
void fatal_exception(uint64_t vector, uint64_t error, uint64_t rip, uint64_t cr2);
const char* last_phase();
const char* fatal_message();
#else
inline void begin() {}
inline void display_ready() {}
inline void replay() {}
inline void checkpoint(const char*) {}
inline void capture(const char*) {}
inline bool fatal(const char*, const char*) { return false; }
inline void fatal_exception(uint64_t, uint64_t, uint64_t, uint64_t) {}
#endif
} // namespace kernel::diagnostic
