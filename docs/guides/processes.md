# Processes, scheduling and memory {#guide_processes}

Process lifetime, runtime loading, synchronization and scheduler policy.
Measurements describe their tested configuration, not universal performance
guarantees.

## Creating and observing processes

- @subpage md_docs_2process-lifecycle "Process creation, signals and observation"
- @subpage md_docs_2spawn "Process spawning"
- @subpage md_docs_2confinement "Process confinement"
- @subpage linux_abi "Confined Linux workers"
- @subpage linux_qualification "Linux runtime qualification"
- @subpage md_docs_2workload-resources "Application resource controls"
- @subpage md_docs_2process-observation "Process observation and accounting"
- @subpage md_docs_2process-limits "Process limits, usage and timers"
- @subpage md_docs_2task-scalability-plan "Dynamic task and process scalability"

## Threads, placement and clocks

- @subpage md_docs_2pthread-runtime "Pthreads and fork lifecycle"
- @subpage md_docs_2synchronization "Synchronization and wait policy"
- @subpage md_docs_2thread-affinity "Thread CPU affinity and placement authority"
- @subpage md_docs_2fast-clock "Fast monotonic and realtime clocks"

## Scheduling policy and measurements

- @subpage md_docs_2scheduler-model "EEVDF accounting models and CPU-local policy core"
- @subpage md_docs_2scheduler-interactive "Interactive scheduling and service latency"
- @subpage md_docs_2scheduler-comparison "Scheduler comparison and measurement workflow"
- @subpage md_docs_2scheduler-plan "Scheduler direction and remaining work"
- @subpage md_docs_2desktop-performance-plan "Measuring desktop responsiveness"

## Address spaces and backing pages

- @subpage md_docs_2x86-execution "x86 execution and protection"
- @subpage md_docs_2process-address-space "Process address spaces and stack protection"
- @subpage md_docs_2vm-pages "Owned pages and residency"
- @subpage md_docs_2shared-memory "Shared-memory resize and invalidation"

## Loading programs and using libc

- @subpage md_docs_2runtime-loader "Native runtime loading"
- @subpage md_docs_2libc-runtime "Libc allocation, streams and conversions"
- @subpage md_docs_2libc-primitives "Libc primitives and porting utilities"
- @subpage libc_portability "Portable libc interfaces"
- @subpage md_docs_2network-addresses "Internet address and numeric resolver APIs"
- @subpage md_docs_2random "Secure randomness and crypto primitives"
