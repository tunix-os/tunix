/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#ifndef jit_TunixTrace_h
#define jit_TunixTrace_h

#include "mozilla/Atomics.h"

#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

namespace js::jit {

// Opt in with the same flag as the Tunix process launcher. Report each
// milestone at most once per process across all runtimes and helper threads.
// Never emit script contents, code addresses or per-call tracing.
enum class TunixJitEvent {
  Native,
  Portable,
  PortableEntry,
  Baseline,
  Ion,
  InlineBailout,
  Limit
};

template <TunixJitEvent event>
inline void TraceTunixJit() {
  static mozilla::Atomic<bool, mozilla::Relaxed> seen(false);
  if (seen || seen.exchange(true) || !getenv("TUNIX_FIREFOX_TRACE")) {
    return;
  }
  static constexpr const char* names[] = {
      "native", "portable", "portable-entry", "baseline", "ion", "inline-bailout"};
  static_assert(sizeof(names) / sizeof(*names) ==
                static_cast<size_t>(TunixJitEvent::Limit));
  fprintf(stderr, "SpiderMonkey pid=%d event=%s\n", getpid(),
          names[static_cast<size_t>(event)]);
}

}  // namespace js::jit

#endif  // jit_TunixTrace_h
