#pragma once
#include <stdint.h>

// Private profiling image symbols. The host reads aligned input cursors before
// injecting keys and stops both vCPUs for bulk snapshots outside the timed path.
// The event records contain no key values.
#if TUNIX_SCHED_WAKE_PROFILE
namespace kernel::thread::interactive {
enum Phase : uint32_t { report, input_fetch, publication, consumption, output };

enum Delay : unsigned { expiry_irq, deferred_delivery, wake_dispatch };

void sent_ipi();
void dispatched();
void event(uint64_t sequence, Phase phase);
void latency(Delay delay, uint64_t ns); // Owner CPU, IF clear.
}
#endif
