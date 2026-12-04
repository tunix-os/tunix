# Desktop scheduling investigation

Reviewed `478224d` on the Ryzen 9950X. The production policy is per-CPU EEVDF
with bounded LLC assistance, weight 1024 and 5 ms requests for ordinary
threads. The default dispatch protection is 50 µs and already has a
`kern.sched.protect_ns` sysctl. Weight governs service share. Request length
influences virtual deadline ordering among eligible threads. A request is not a
guarantee of that much uninterrupted CPU time. See [the accounting model](../docs/scheduler-model.md).

## Guest experiment

Two host-KVM vCPUs on cores 1/2 of one LLC, helpers on 0/8/16/24, verified
affinities before and after measurement. Same BIOS BusyBox/ext2 image profile,
non-LTO, no guest task pinning. A foreground session slept for 10 ms, timestamped
its return, then wrote a byte to a raw PTY master and read it from the slave.

Each of three runs per kernel used 8 warmups and 240 measured samples per load,
with 0, 2 or 6 ordinary CPU-bound child processes. The second kernel changed
the initial EEVDF request length to 1 ms; weight, protection and the 5 ms
balance interval were identical. The production tree received no policy change.

| CPU competitors | Stock p99 sleep overshoot | Stock p99 PTY | Stock p99 combined | 1 ms p99 combined |
| ---: | ---: | ---: | ---: | ---: |
| 0 | 18 µs | 19 µs | 36 µs | 90 µs |
| 2 | 144 µs | 3.50 ms | 3.52 ms | 1.86 ms |
| 6 | 10.02 ms | 20.16 ms | 27.04 ms | 6.77 ms |

Cells are medians of the three within-run percentiles. Combined measures time
from the intended wake to read completion for the same sample. At six competitors
58/720 stock samples exceeded 16.67 ms versus 0/720 short-request samples. The
largest stock sample was 49.15 ms. These are serialized synthetic arrivals.
They omit hardware input, display, compositing, and events arriving while the
probe is late. They cannot establish frame delivery rates. Ordered A/B runs on
one host screen hypotheses; rotate the order for policy qualification.

In a separate fixed two-second interval six migratable compute processes ran a
dependent integer recurrence and counted completed iterations. Median aggregate
went from 5.431 billion to 5.373 billion (about −1.1%). Every child made progress.
This is one compute control. It does not cover parallel builds, memory traffic,
power consumption, or NIC/storage interrupt load.

## Findings and recommended order

1. **Measure the stages on the actual critical path.** Existing PERF_TESTS
   wake timestamps begin at notification and end at dispatch. They miss time
   between timer expiry and deferred callback, waiting inside a service queue,
   and delay after a worker is dispatched. Record sampled per-CPU histograms
   and bounded correlation IDs for input arrival, publish, wake, dispatch,
   consumption and output. Keep instrumentation off the default fast path.
   Start with raw PTY, real key-to-echo and a synthetic periodic producer
   feeding a compositor-like consumer. Use absolute 60/120 Hz releases and count
   skipped releases, alongside p95/p99, background progress, switches and IPIs.
2. **Make request length an experiment first.** Add a bounded scheduler sysctl
   applied on request renewal. Preserve remaining service and virtual debt on
   wake, yield, migration and policy changes. Compare 1/2/5 ms and then shorter
   requests for observed short CPU bursts at normal weight. Measure input
   latency alongside mixed builds/downloads; compare same-LLC, split-LLC and
   physical N100 results. Shortening requests improved overloaded tails here,
   while idle-tail differences and throughput give reasons to test more loads.
3. **Remove service polling delays separately.** The raw PTY test bypasses
   input-srv and terminal-srv’s physical VT loop. Input drains up to 64 events
   then sleeps for 1 ms even after exhausting the batch. The VT owner switches
   to a 1 ms timed wait after 64 idle scans. Use race-free arm/rescan and
   notification for raw input, peer changes and shared input publication.
   Sleep until work or the earliest repeat, blink, lease or retry deadline;
   budget exhaustion should rescan if work remains. Keep device-specific IRQ
   and HID work in their current layers.
4. **Investigate wake placement before priority inheritance.** In
   kernel/proc/wait.cpp the wait protocol takes a migration pin even for
   untimed waits and retains it until the resumed thread cleans up. In
   kernel/proc/thread.cpp an attached fair task typically wakes on its fair
   owner CPU. Assistance considers only movable queued tasks. Measure how
   often a different allowed physical core was idle while a waiter was ready
   but pinned. For untimed waits, audit off-stack publication, wait-queue
   ownership and affinity changes before experimenting with a same-LLC idle
   target. Timed waits additionally need sound timer cancellation ownership.
5. **Handle dependencies per request.** First distinguish a worker waiting to
   run from work waiting behind bulk jobs inside an already-running worker.
   Bound batches and provide fair service across clients at the latter queue.
   If traces demonstrate scheduling inversion, prototype a short-lived latency
   hint on a kernel-verified blocking edge to an exact service incarnation
   and worker. End it on completion, timeout, cancellation, exit or replacement.
   Preserve the caller’s fair-share accounting, cap duration and chain depth,
   and prevent fan-out multiplying budget. A signed role, writable shared
   queue, PTY foreground group, or client-supplied priority alone cannot confer
   system priority. Async device completions and mixed-client network batches
   often lack a single blocked donor; give these bounded independent service.
   Keep the uncontended shared-memory path free of per-message kernel calls.

Relevant code includes kernel/proc/{thread,wait,fair_policy,fair_account}.cpp,
kernel/irq/timer.cpp, userspace/services/{input,terminal}/main.cpp and the
[existing service dependency measurements](../docs/service-dependencies.md).
