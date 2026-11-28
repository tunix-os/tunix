#pragma once
#include <stddef.h>
#include <stdint.h>

#ifndef TUNIX_DIAGNOSTIC_BOOT
#define TUNIX_DIAGNOSTIC_BOOT 0
#endif
#ifndef TUNIX_HARDWARE_SURVEY
#define TUNIX_HARDWARE_SURVEY 0
#endif

namespace kernel::diagnostic {
#if TUNIX_DIAGNOSTIC_BOOT
void replay(); // Present the diagnostic screen after init launch.
#else
inline void replay() {}
#endif

#if TUNIX_DIAGNOSTIC_BOOT || TUNIX_HARDWARE_SURVEY
void begin();
void prepare_transcript(size_t processors);
void display_ready();
#if TUNIX_HARDWARE_SURVEY
/// Publish one immutable BSP summary for the fatal display and sealed transcript.
void handoff_summary(const char* format, ...);
void seal(); // Stop collection before signed survey init streams the transcript.
#endif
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
inline void prepare_transcript(size_t) {}
inline void display_ready() {}
inline void checkpoint(const char*) {}
inline void capture(const char*) {}
inline bool fatal(const char*, const char*) { return false; }
inline void fatal_exception(uint64_t, uint64_t, uint64_t, uint64_t) {}
#endif
} // namespace kernel::diagnostic
