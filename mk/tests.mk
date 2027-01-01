# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

EXT2_INDEXED ?= 0

HOST_CXX ?= g++
HOST_CC ?= cc

.PHONY: test-service-notification
test: test-service-notification
test-service-notification: $(BUILD_DIR)/tests/service_notification_test
	$<
$(BUILD_DIR)/tests/service_notification_test: tests/service_notification_test.cpp userspace/services/notification.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -pthread -fsanitize=address,undefined -fno-pie -no-pie "$<" -o "$@"

USER_TEST_ACCEL ?= kvm
USER_TEST_CPU ?= host,migratable=off
USER_TEST_CPUS ?= 4
USER_TEST_CPU_PM ?= $(if $(and $(filter kvm,$(USER_TEST_ACCEL)),$(filter mwaitx,$(QEMU_WAIT_PROFILE))),1,0)
.PHONY: test-userspace test-user-irqs test-keyboard test-pthreads
test-pthreads test-sync: test-userspace
# These profiles retain keytest for static PIE/TLS and keyboard coverage.
# Native shell coverage lives in test-bash.
test-userspace test-user-irqs:
	$(MAKE) disk check-gpr BUILD_DIR="$(BUILD_DIR)/userspace-test" BASH=0 SELF_TESTS=1
	$(PYTHON) tools/smoke.py --qemu "$(QEMU)" --disk "$(BUILD_DIR)/userspace-test/images/tunix.img" \
	  --accel "$(USER_TEST_ACCEL)" --cpu "$(USER_TEST_CPU)" --cpus "$(USER_TEST_CPUS)" --timeout 90 $(if $(filter 1,$(USER_TEST_CPU_PM)),--cpu-pm) \
	  --expect 'keytest: ready>' \
	  $(if $(filter eevdf,$(SCHED_POLICY)),--require 'scheduler: realtime dispatch and FIFO/RR ordering passed') \
	  $(if $(filter eevdf,$(SCHED_POLICY)),--require 'scheduler: priority sources compose and preserve base policy') \
	  $(if $(filter eevdf,$(SCHED_POLICY)),--require 'scheduler: realtime bandwidth exhaustion and replenishment passed') \
	  $(if $(filter eevdf,$(SCHED_POLICY)),--require 'userspace: realtime scheduling authority and creation attributes passed') \
	  $(if $(filter eevdf,$(SCHED_POLICY)),--require 'userspace: fair niceness with resource authority and latency hints passed') \
	  $(if $(filter eevdf,$(SCHED_POLICY)),--require 'userspace: live fair CPU shares passed') \
	  $(if $(filter eevdf,$(SCHED_POLICY)),--require 'userspace: process scheduler queries and cross-process authority passed') \
	  $(if $(filter eevdf,$(SCHED_POLICY)),--require 'userspace: pthread mutex ceilings and robust owner recovery passed') \
	  $(if $(filter eevdf,$(SCHED_POLICY)),--require 'userspace: transitive pthread priority inheritance and withdrawal passed') \
	  $(if $(and $(filter eevdf,$(SCHED_POLICY)),$(filter-out 1,$(USER_TEST_CPUS))),--require 'scheduler: realtime affinity queue handoff passed') \
	  --require 'vfs: variable descriptor reservation, rollback and commit passed' \
	  --require 'user-vm: service mappings exceeded 8192 regions and 64 MiB; charge reclaimed' \
	  --require 'tunix: userspace process and IRQ tests passed' \
	  --require 'userspace: waitid selectors, job events and transactional WNOWAIT passed' \
	  --require 'userspace: deferred cancellation, cleanup, join, mask and pipe I/O passed' \
	  --require 'userspace: execvpe PATH and explicit environment passed' \
	  --require 'userspace: stack-derived exec budget and per-string limit passed' \
	  --require 'userspace: asynchronous cancellation, CET cleanup and pending enable passed' \
	  --require 'userspace: POSIX file advice errors, offsets and authority passed' \
	  --require 'userspace: memory locks, budget, split and fork passed' \
	  --require 'userspace: future memory locks, admission rollback and stack growth passed' \
	  --require 'userspace: realtime signal FIFO, quotas, retirement and siginfo passed' \
	  --require 'userspace: native signal and timer descriptors passed' \
	  --require 'userspace: POSIX timer objects, overruns, fork and UTC steps passed' \
	  --require 'userspace: execution CPU timers, parked clocks and sibling retirement passed' \
	  --require 'userspace: CPU limits, inheritance, idle accounting and signals passed' \
	  --require 'userspace: SIGEV_THREAD timer delivery, attributes, growth and fork passed' \
	  --require 'userspace: SIGEV_THREAD queue delivery and withdrawal passed' \
	  --require 'userspace: RLIMIT_NOFILE caller admission and inherited descriptors passed' \
	  --require 'stacks: demand growth, limits, guard overflow, pthreads, signals, fork/exec passed' \
	  --require 'vfs: open/unlink, close-during-I/O and namespace reclamation passed' \
	  --require 'vfs: namespace rename/unlink, generations, copied cookies and concurrent lookup passed' \
	  --require 'vfs: indexed 5000 managed directory entries and resumed across a removed cookie' \
	  --require 'vfs: scoped attachment traversal, independent views and detach passed' \
	  --require 'vfs: namespace cloning, identity remap, retained growth and rollback passed' \
	  --require 'vfs: shared/slave direction, atomic fanout, quotas and master retirement passed' \
	  --require 'vfs: attach and detach propagated across 96 namespaces' \
	  --require 'vfs: 2100 live propagation groups, clone and retirement passed' \
	  --require 'vfs: cloned and listed 98 attachments with atomic mount quota rollback' \
	  --require 'vfs: local walk leases permit peer publication and exclude backing rename passed' \
	  --require 'servicefs: scoped private clones, provider retirement and stale replacement passed' \
	  --require 'vfs: cache identity, dirty versions, metadata reserve and failed-flush retention passed' \
	  --require 'vfs: batched replacement allocation rollback, ordered publication and pin release passed' \
	  --require 'vfs: detached read pins, writer precedence, cancellation and publication passed' \
	  --require 'vfs: detached write snapshots, redirty versions and refused admission passed' \
	  --require 'vfs: bounded reclaim lookahead preserves aging and groups cold neighbors passed' \
	  --require 'pty: allocation, line discipline, raw I/O, rights and forkpty passed' \
	  --require 'pty: 320 live pairs, status page growth, tunable admission and retirement passed' \
	  --require 'userspace: controlling terminal/foreground authority/lifetime passed' \
	  --require 'userspace: thread affinity identity, authority, inheritance and placement passed' \
	  --require 'userspace: filesystem context thread/fork/exec ownership passed' \
	  --require 'userspace: mount namespace handles, switching, inheritance and helper retirement passed' \
	  --require 'userspace: mount namespace effective-UID quotas passed' \
	  --require 'userspace: checked copies/boundaries/COW/fork/exec/signals/protection passed' \
	  --require 'userspace: terminal service authority/hangup/restart passed' \
	  --require 'userspace: direct terminal writes/fork/rights/foreground/CLONE_VM passed' \
	  --require 'userspace: sessions/inheritance/group isolation/SID lifetime passed' \
	  --require 'network-runtime: two owners, leases, credits, timers and recovery passed' \
	  --require 'network-nic: registration, credits, cancellation and retirement passed' \
	  --require 'network internet primitives: passed' \
	  --require 'network UDP: wire, bind shards and receive offers passed' \
	  --require 'network TCP: sequence arithmetic, checked wire and options passed' \
	  --require 'network DNS wire: canonical names, compression, matched envelopes, EDNS and hostile bounds passed' \
	  --require 'network DNS transactions: identity, retries, EDNS, TCP fallback, pressure and cancellation passed' \
	  --require 'network DNS answers/cache: alias ownership, negative proofs, view isolation, TTL and eviction passed' \
	  --require 'network DNS pending: coalescing, waiter deadlines, cancellation, quotas and producer retirement passed' \
	  --require 'network DNS sockets: native UDP/TCP, scoped endpoints, offers, backpressure and framing passed' \
	  --require 'network DNS owner: native jobs, coalescing, cache, alias deadlines and lifecycle passed' \
	  --require 'network DNS service: descriptor offers, policy and native transport passed' \
	  --require 'network DNS domains: label-aware routes and immutable search candidate growth passed' \
	  --require 'network DHCPv4: wire framing, identity, route options and lease deadlines passed' \
	  --require 'network IPv6: addresses, extension bounds, fragments and transport checksums passed' \
	  --require 'network DHCPv6: message framing, identity, IA_NA, DNS and lease timers passed' \
	  --require 'libc: Internet address conversion and numeric resolver tests passed' \
	  --require 'userspace: Fortuna devices, random APIs and spawn lifecycle passed' \
	  --require 'userspace: vectored I/O and atomic signal-mask waits passed' \
	  --require 'userspace: libc expansion strings/options/paths/glob/config passed' \
	  --require 'fast-clock: auxv, readonly mapping, migration, signal, fork/exec and fallback passed' \
	  --require 'userspace: libc UTC calendar/formatting passed' \
	  --require 'userspace: libc path access/real IDs/confinement passed' \
	  --require 'userspace: libc account/sleep/terminal/abort passed' \
	  --require 'userspace: stable login identity, credential separation and fork/exec passed' \
	  --require 'native salt/KAT/workers passed' \
	  --require 'userspace: process timers, signals, waits, threads and fork/exec retirement passed' \
	  --require 'userspace: libc sorting/search passed' \
	  --require 'userspace: libc CET nonlocal jumps/signals passed' \
	  --require 'userspace: libc floating conversions passed' \
	  --require 'userspace: libc environment/locale/fork passed' \
	  --require 'userspace: libc formatting/conversions passed' \
	  --require 'userspace: libc stdio/fork passed' \
	  --require 'userspace: wide stdio orientation, UTF-8 and partial input passed' \
	  --require 'userspace: wide scanf locale, scalar lookahead and allocation passed' \
	  --require 'userspace: wide memory stream seek, publication and growth passed' \
	  --require 'userspace: libc allocation/fork passed' \
	  --require 'userspace: libc string boundaries passed' \
	  --require 'userspace: static PIE pthread TLS passed' \
	  --require 'userspace: VM rollback/COW OOM passed' \
	  --require 'userspace: service binding allocation/rollback matrix passed' \
	  --require 'userspace: demand paging/KPTI/ELF validation passed' \
	  --require 'userspace: exec address placement and inherited THP controls passed' \
	  --require 'userspace: concurrent futex keying across PMD splits passed' \
	  --require 'userspace: native VM advice, folios and fork policies passed' \
	  --require 'userspace: parallel demand/COW faults passed' \
	  --require 'userspace: fork/COW/faults/wait passed' \
	  --require 'userspace: clone/TLS/SIMD/futex passed' \
	  --require 'userspace: targeted futex/deadline/retirement tests passed' \
	  --require 'userspace: pthread lifecycle/TLS/reclamation passed' \
	  --require 'userspace: pthread synchronization passed' \
	  --require 'userspace: private and shared robust mutex recovery passed' \
	  --require 'userspace: atfork ordering/ownership/once passed' \
	  --require 'userspace: PKRU thread/fork/signal preservation passed' \
	  --require 'userspace: CET return/store/WRSS enforcement passed' \
	  --require 'userspace: concurrent VM region split/coalesce passed' \
	  --require 'userspace: signals/masks/restart/stop/continue passed' \
	  --require 'userspace: exec/descriptor inheritance passed' \
	  --require 'userspace: dynamic PIE/TLS/RELRO passed' \
	  --require 'userspace: SMP lifecycle/fork/exit/exec stress passed' \
	  --require 'userspace: hardware IRQ driver/wait/ack/exit passed' \
	  --require 'userspace: combined event/FD wait, aliases and retirement passed' \
	  --require 'userspace: independent directional events and multi-word waits passed' \
	  --require 'userspace: 128-predicate event vectors and high-slot wake passed' \
	  --require 'userspace: asynchronous service dependencies, cancellation and loss passed' \
	  --require 'userspace: shared rings passed' \
	  --require 'userspace: SysV semaphore sets passed' \
	  --require 'userspace: SysV typed messages passed' \
	  --require 'userspace: POSIX priority queues passed' \
	  --require 'userspace: POSIX queue one-shot notifications and retirement passed' \
	  --require 'userspace: live shared resize EOF/aliases/futex/events passed' \
	  --require 'userspace: POSIX named memory/semaphores passed' \
	  --require 'userspace: SysV shared attachments passed' \
	  --require 'userspace: process-shared synchronization passed' \
	  --require 'userspace: shared memory/futex/seals passed' \
	  --require 'userspace: scoped services/recovery passed' \
	  --require 'userspace: bounded service execution passed' \
	  --require 'vfs: full-page replacement skips reads and preserves partial-page neighbors passed' \
	  --require 'vfs: range I/O, readahead retirement, publication and dirty throttling passed' \
	  --require 'vfs: scoped dependency completion, device fairness and dirty-age admission passed' \
	  --require 'storage-profile: nested CPU/wall timing across parked threads passed' \
	  --require 'vfs: logical readahead cancellation and canonical range retry passed' \
	  --require 'vfs: dynamic descriptor OOM, sharded hits and hot/cold refault aging passed' \
	  --require 'vfs: shared-domain resident reads and concurrent ownership passed' \
	  --require 'vfs: cold write preparation batches reads and preserves fallback passed' \
	  --require 'vfs: full-page write preparation skips fills and preserves partial boundaries passed' \
	  --require 'userspace: service client tokens/timeout/EINTR passed' \
	  --require 'userspace: service client unknown/restart passed' \
	  --require 'userspace: service client reply validation passed' \
	  --require 'userspace: service shared pools/lifecycle/retention passed' \
	  --require 'userspace: service inherited endpoint lifetime passed' \
	  --require 'userspace: service mixed-client progress passed' \
	  --require 'userspace: service setup failure rollback passed' \
	  --require 'userspace: service startup quota rollback passed' \
	  --require 'userspace: descriptor transfer passed' \
	  --require 'userspace: channels/pipes/poll passed' \
	  --require 'userspace: isolated launch, descriptor ceilings and IPC domains passed' \
	  --require 'userspace: credentials/capability mode passed' \
	  --require 'userspace: descriptor authority/growth passed' \
	  --require 'userspace: sparse descriptors passed' \
	  --require 'userspace: VFS/devfs/descriptors passed'
test-keyboard:
	$(MAKE) disk check-gpr BUILD_DIR="$(BUILD_DIR)/keyboard-test" BASH=0 SELF_TESTS=1
	$(PYTHON) tools/keyboard_test.py --qemu "$(QEMU)" --disk "$(BUILD_DIR)/keyboard-test/images/tunix.img" \
	  --accel "$(USER_TEST_ACCEL)" --cpu "$(USER_TEST_CPU)" --cpus "$(USER_TEST_CPUS)" --require-vfs-tests

.PHONY: test test-faults test-interrupts
# Host tests exercise the production parser and allocator with synthetic maps.
test: $(BUILD_DIR)/tests/ldso_test $(BUILD_DIR)/tests/user_regions_test $(BUILD_DIR)/tests/console_test $(BUILD_DIR)/tests/xsavec_test $(BUILD_DIR)/tests/cpu_policy_test $(BUILD_DIR)/tests/xstate_test $(BUILD_DIR)/tests/memory_test $(BUILD_DIR)/tests/heap_test $(BUILD_DIR)/tests/acpi_test $(BUILD_DIR)/tests/deferred_test $(BUILD_DIR)/tests/timer_test
	$(BUILD_DIR)/tests/thread_abi_test
	$(BUILD_DIR)/tests/ldso_test
	$(BUILD_DIR)/tests/user_regions_test
	$(BUILD_DIR)/tests/console_test
	$(BUILD_DIR)/tests/xsavec_test
	$(BUILD_DIR)/tests/cpu_policy_test
	$(BUILD_DIR)/tests/xstate_test
	$(BUILD_DIR)/tests/memory_test
	$(BUILD_DIR)/tests/heap_test
	$(BUILD_DIR)/tests/acpi_test
	$(BUILD_DIR)/tests/deferred_test
	$(BUILD_DIR)/tests/timer_test

$(BUILD_DIR)/tests/console_test: tests/console_test.cpp kernel/console.cpp kernel/debug.cpp kernel/include/kernel/format.hpp kernel/include/kernel/log.hpp \
  kernel/include/kernel/diagnostic.hpp include/tunix/log_style.hpp include/tunix/terminal_cursor.h \
  kernel/include/kernel/console.hpp kernel/include/kernel/color.hpp kernel/include/kernel/debug.hpp \
  kernel/include/kernel/cpu.hpp kernel/include/kernel/spinlock.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -Ikernel/include -Iinclude \
	  -DTUNIX_SCHED_DEBUG=0 -DTUNIX_LOG_LEVEL=4 -fsanitize=address,undefined \
	  -fno-sanitize-recover=all tests/console_test.cpp kernel/console.cpp kernel/debug.cpp -pthread -o "$@"

$(BUILD_DIR)/tests/cpu_policy_test: tests/cpu_policy_test.cpp kernel/include/kernel/cpu_policy.hpp \
  kernel/include/kernel/x86_features.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -Ikernel/include \
	  -fsanitize=undefined -fno-sanitize-recover=all "$<" -o "$@"

$(BUILD_DIR)/tests/xsavec_test: tests/xsavec_test.cpp kernel/arch/x86_64/xstate_entry.S kernel/include/kernel/xstate.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -mno-red-zone -Ikernel/include \
	  tests/xsavec_test.cpp kernel/arch/x86_64/xstate_entry.S -o "$@"

.PHONY: test-baseline benchmark
KVM_TEST_CPU ?= host,migratable=off
KVM_TEST_CPUS ?= 4
.PHONY: test-kvm test-kvm-monitor

# A completed boot is insufficient for feature validation: require the common
# TSC marker, then independently verify the forced reference/HLT fallback.
test-kvm:
	$(MAKE) disk check-gpr BUILD_DIR="$(BUILD_DIR)/kvm" SELF_TESTS=1
	$(PYTHON) tools/smoke.py --qemu "$(QEMU)" --disk "$(BUILD_DIR)/kvm/images/tunix.img" \
	  --accel kvm --cpu "$(KVM_TEST_CPU)" --cpus "$(KVM_TEST_CPUS)" --timeout 45 \
	  --require 'hardware: clock source=common-TSC' --require 'hardware: TLB replacement/shootdown=passed' \
	  --require 'hardware: idle IPI/timer/work wakeups=passed'
	$(MAKE) disk check-gpr BUILD_DIR="$(BUILD_DIR)/kvm-reference" SELF_TESTS=1 FORCE_REFERENCE_CLOCK=1 MONITOR_IDLE=0
	$(PYTHON) tools/smoke.py --qemu "$(QEMU)" --disk "$(BUILD_DIR)/kvm-reference/images/tunix.img" \
	  --accel kvm --cpu "$(KVM_TEST_CPU)" --cpus "$(KVM_TEST_CPUS)" --timeout 45 \
	  --require 'hardware: clock source=reference' --require 'hardware: TLB replacement/shootdown=passed' \
	  --require 'hardware: idle IPI/timer/work wakeups=passed monitor-CPUs=0'

# Native monitor waits are an explicit opt-in: cpu-pm disables selected KVM exits.
# Run with at least two vCPUs so secondary idle entry/return can be observed.
test-kvm-monitor:
	@test "$(KVM_TEST_CPUS)" -ge 2 || { echo 'test-kvm-monitor needs KVM_TEST_CPUS >= 2' >&2; exit 1; }
	$(MAKE) disk check-gpr BUILD_DIR="$(BUILD_DIR)/kvm-monitor" SELF_TESTS=1 MONITOR_IDLE=1
	$(PYTHON) tools/smoke.py --qemu "$(QEMU)" --disk "$(BUILD_DIR)/kvm-monitor/images/tunix.img" \
	  --accel kvm --cpu "$(KVM_TEST_CPU)" --cpu-pm --cpus "$(KVM_TEST_CPUS)" --timeout 45 \
	  --require 'hardware: clock source=common-TSC' --require 'idle=MONITOR' \
	  --require 'hardware: TLB replacement/shootdown=passed' --require 'hardware: idle IPI/timer/work wakeups=passed'

test-baseline: disk
	$(PYTHON) tools/smoke.py --qemu "$(QEMU)" --disk "$(DISK_IMAGE)" --accel tcg --cpu qemu64 \
	  --expect 'tunix: CPU requires Zen 3/Tiger Lake feature baseline (INVPCID/PKU/SHSTK)'
	@for feature in ssse3 sha-ni movbe bmi2 smep smap invpcid pku cet-ss clflushopt clwb xsaveopt xsavec; do \
	  $(PYTHON) tools/smoke.py --qemu "$(QEMU)" --disk "$(DISK_IMAGE)" \
	    --accel kvm --cpu "$(KVM_TEST_CPU),$$feature=off" \
	    --expect 'tunix: CPU requires Zen 3/Tiger Lake feature baseline (INVPCID/PKU/SHSTK)' || exit 1; \
	done

# Leave host CPU capacity for QEMU helpers and other work on the four-core N100.
# Explicit command-line CPU counts still override these performance defaults.
benchmark: QEMU_CPUS = 2
benchmark:
	$(MAKE) disk BUILD_DIR="$(BUILD_DIR)/benchmark" PERF_TESTS=1
	$(PYTHON) tools/smoke.py --qemu "$(QEMU)" --disk "$(BUILD_DIR)/benchmark/images/tunix.img" \
	  --cpu "$(QEMU_CPU)" --accel "$(QEMU_ACCEL)" --cpus "$(QEMU_CPUS)" --timeout 60

$(BUILD_DIR)/tests/timer_test: tests/timer_test.cpp kernel/irq/timer_queue.cpp kernel/include/kernel/timer.hpp kernel/include/kernel/deferred.hpp kernel/include/kernel/clock.hpp include/tunix/clock_page.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -Ikernel/include -Iinclude \
	  -fsanitize=address,undefined -fno-sanitize-recover=all \
	  tests/timer_test.cpp kernel/irq/timer_queue.cpp -o "$@"

.PHONY: test-platform
test-platform: disk
	$(PYTHON) tools/smoke.py --qemu "$(QEMU)" --disk "$(DISK_IMAGE)" --cpus 4
	$(PYTHON) tools/smoke.py --qemu "$(QEMU)" --disk "$(DISK_IMAGE)" --machine q35 --cpus 4 --cpu "$(KVM_TEST_CPU)"
	$(PYTHON) tools/smoke.py --qemu "$(QEMU)" --disk "$(DISK_IMAGE)" --machine pc,hpet=off --cpus 4 --cpu "$(KVM_TEST_CPU)" --memory 5G
	$(PYTHON) tools/smoke.py --qemu "$(QEMU)" --disk "$(DISK_IMAGE)" --topology 6,sockets=2,cores=3,threads=1

$(BUILD_DIR)/tests/acpi_test: tests/acpi_test.cpp tests/hardware_heap.cpp kernel/firmware/acpi.cpp kernel/firmware/io_tables.cpp kernel/device/contract.cpp kernel/include/kernel/acpi.hpp kernel/include/kernel/memory.hpp kernel/include/kernel/io_firmware.hpp kernel/include/kernel/device_contract.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -Ikernel/include \
	  -fsanitize=address,undefined -fno-sanitize-recover=all \
	  tests/acpi_test.cpp tests/hardware_heap.cpp kernel/firmware/acpi.cpp kernel/firmware/io_tables.cpp kernel/device/contract.cpp -o "$@"

$(BUILD_DIR)/tests/deferred_test: tests/deferred_test.cpp kernel/irq/deferred.cpp kernel/include/kernel/deferred.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -Ikernel/include \
	  -fsanitize=address,undefined -fno-sanitize-recover=all \
	  tests/deferred_test.cpp kernel/irq/deferred.cpp -o "$@"

$(BUILD_DIR)/tests/heap_test: tests/heap_test.cpp kernel/mm/heap.cpp \
  kernel/include/kernel/heap.hpp kernel/include/kernel/virtual_memory.hpp kernel/include/kernel/memory.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -Ikernel/include \
	  -fsanitize=address,undefined -fno-sanitize-recover=all \
	  tests/heap_test.cpp kernel/mm/heap.cpp -o "$@"

$(BUILD_DIR)/tests/memory_test: tests/memory_test.cpp kernel/mm/boot_info.cpp \
  kernel/mm/page_allocator.cpp kernel/include/kernel/memory.hpp kernel/include/kernel/folio.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -Ikernel/include \
	  -fsanitize=undefined -fno-sanitize-recover=all \
	  tests/memory_test.cpp kernel/mm/boot_info.cpp kernel/mm/page_allocator.cpp -pthread -o "$@"

# Separate output directories keep deliberate faults out of the normal kernel.
test-faults:
	$(MAKE) disk BUILD_DIR="$(BUILD_DIR)/fault-null" MM_FAULT_TEST=1
	$(PYTHON) tools/smoke.py --qemu "$(QEMU)" --disk "$(BUILD_DIR)/fault-null/images/tunix.img" \
	  --expect 'tunix: exception vector=0x000000000000000e error=0x0000000000000000'
	$(MAKE) disk BUILD_DIR="$(BUILD_DIR)/fault-write" MM_FAULT_TEST=2
	$(PYTHON) tools/smoke.py --qemu "$(QEMU)" --disk "$(BUILD_DIR)/fault-write/images/tunix.img" \
	  --expect ' link-rip=' --require 'tunix: exception vector=0x000000000000000e error=0x0000000000000003'
	$(MAKE) disk BUILD_DIR="$(BUILD_DIR)/fault-nx" MM_FAULT_TEST=3
	$(PYTHON) tools/smoke.py --qemu "$(QEMU)" --disk "$(BUILD_DIR)/fault-nx/images/tunix.img" \
	  --expect 'tunix: exception vector=0x000000000000000e error=0x0000000000000011'
	$(MAKE) disk BUILD_DIR="$(BUILD_DIR)/fault-guard" MM_FAULT_TEST=4
	$(PYTHON) tools/smoke.py --qemu "$(QEMU)" --disk "$(BUILD_DIR)/fault-guard/images/tunix.img" \
	  --expect 'tunix: exception vector=0x000000000000000e error=0x0000000000000000'
	$(MAKE) disk BUILD_DIR="$(BUILD_DIR)/fault-alias" MM_FAULT_TEST=5
	$(PYTHON) tools/smoke.py --qemu "$(QEMU)" --disk "$(BUILD_DIR)/fault-alias/images/tunix.img" \
	  --expect 'tunix: exception vector=0x000000000000000e error=0x0000000000000003'
	$(MAKE) disk BUILD_DIR="$(BUILD_DIR)/fault-unmapped" MM_FAULT_TEST=6
	$(PYTHON) tools/smoke.py --qemu "$(QEMU)" --disk "$(BUILD_DIR)/fault-unmapped/images/tunix.img" \
	  --expect 'tunix: exception vector=0x000000000000000e error=0x0000000000000000'
	$(MAKE) disk BUILD_DIR="$(BUILD_DIR)/fault-protect" MM_FAULT_TEST=7
	$(PYTHON) tools/smoke.py --qemu "$(QEMU)" --disk "$(BUILD_DIR)/fault-protect/images/tunix.img" \
	  --expect 'tunix: exception vector=0x000000000000000e error=0x0000000000000003'

test-interrupts: smoke
	$(MAKE) disk BUILD_DIR="$(BUILD_DIR)/fault-double" INTERRUPT_FAULT_TEST=1
	$(PYTHON) tools/smoke.py --qemu "$(QEMU)" --disk "$(BUILD_DIR)/fault-double/images/tunix.img" \
	  --expect 'stack=IST1'
	$(MAKE) disk BUILD_DIR="$(BUILD_DIR)/fault-gp" INTERRUPT_FAULT_TEST=2
	$(PYTHON) tools/smoke.py --qemu "$(QEMU)" --disk "$(BUILD_DIR)/fault-gp/images/tunix.img" \
	  --expect 'tunix: exception vector=0x000000000000000d error=0x000000000000fffc'
	$(MAKE) disk BUILD_DIR="$(BUILD_DIR)/fault-ud" INTERRUPT_FAULT_TEST=3
	$(PYTHON) tools/smoke.py --qemu "$(QEMU)" --disk "$(BUILD_DIR)/fault-ud/images/tunix.img" \
	  --expect 'tunix: exception vector=0x0000000000000006 error=0x0000000000000000'
	$(MAKE) disk BUILD_DIR="$(BUILD_DIR)/fault-unhandled" INTERRUPT_FAULT_TEST=4
	$(PYTHON) tools/smoke.py --qemu "$(QEMU)" --disk "$(BUILD_DIR)/fault-unhandled/images/tunix.img" \
	  --expect 'tunix: exception vector=0x00000000000000f1 error=0x0000000000000000'

$(BUILD_DIR)/tests/xstate_test: tests/xstate_test.cpp kernel/include/kernel/xstate.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -Ikernel/include \
	  -fsanitize=undefined -fno-sanitize-recover=all tests/xstate_test.cpp -o "$@"

# Each xstate variant also runs the normal userspace service wait tests.
XSTATE_VM = --cpus "$(KVM_TEST_CPUS)" --cpu "$(KVM_TEST_CPU)" $(if $(filter 1,$(USER_TEST_CPU_PM)),--cpu-pm)
.PHONY: test-xstate
test-xstate: disk
	$(PYTHON) tools/smoke.py --qemu "$(QEMU)" --disk "$(DISK_IMAGE)" $(XSTATE_VM) \
	  --timeout 60 --expect 'tunix: userspace process and IRQ tests passed' \
	  --require 'userspace: PKRU thread/fork/signal preservation passed'
	$(MAKE) disk BUILD_DIR="$(BUILD_DIR)/plain-xsave" FORCE_XSAVE=1 FORCE_FXSAVE=0 FORCE_MSR_TLS=1
	$(PYTHON) tools/smoke.py --qemu "$(QEMU)" --disk "$(BUILD_DIR)/plain-xsave/images/tunix.img" $(XSTATE_VM) \
	  --timeout 60 --expect 'tunix: userspace process and IRQ tests passed' \
	  --require 'userspace: PKRU thread/fork/signal preservation passed'
	$(MAKE) disk BUILD_DIR="$(BUILD_DIR)/fxsave" FORCE_FXSAVE=1 FORCE_XSAVE=0 FORCE_MSR_TLS=1
	$(PYTHON) tools/smoke.py --qemu "$(QEMU)" --disk "$(BUILD_DIR)/fxsave/images/tunix.img" $(XSTATE_VM) \
	  --timeout 60 --expect 'tunix: userspace process and IRQ tests passed' \
	  --require 'userspace: PKRU thread/fork/signal preservation passed'
	$(MAKE) disk BUILD_DIR="$(BUILD_DIR)/compacted" FORCE_FXSAVE=0 FORCE_XSAVE=0 FORCE_XSAVEC=1
	$(PYTHON) tools/smoke.py --qemu "$(QEMU)" --disk "$(BUILD_DIR)/compacted/images/tunix.img" $(XSTATE_VM) --timeout 60 \
	  --expect 'tunix: userspace process and IRQ tests passed'

$(BUILD_DIR)/tests/user_regions_test: tests/user_regions_test.cpp kernel/mm/user_regions.cpp \
    kernel/include/kernel/user_regions.hpp kernel/include/kernel/user_pmd.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -Ikernel/include \
	  -fsanitize=address,undefined -fno-sanitize-recover=all \
	  tests/user_regions_test.cpp kernel/mm/user_regions.cpp -o "$@"

$(BUILD_DIR)/tests/ldso_test: tests/ldso_test.cpp userspace/ldso/relr.hpp include/tunix/loader_path.hpp userspace/ldso/main.cpp userspace/ldso/version.hpp userspace/ldso/symbol_index.hpp userspace/ldso/load.hpp userspace/ldso/relocation.hpp userspace/ldso/protection.hpp userspace/ldso/callbacks.hpp include/tunix/loader_handoff.hpp include/tunix/loader_object.hpp include/tunix/elf_properties.hpp include/tunix/image_layout.hpp include/tunix/tls_layout.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -fsanitize=address,undefined \
	  -fno-sanitize-recover=all -Iinclude "$<" -o "$@"

.PHONY: test-cet
test-cet: test-userspace
	@for variant in 1 2 3 4; do \
	  $(MAKE) disk BUILD_DIR="$(BUILD_DIR)/cet-fault-$$variant" CET_FAULT_TEST=$$variant || exit 1; \
	  case $$variant in \
	    1) expected='tunix: exception vector=0x0000000000000015';; \
	    2|3) expected='tunix: exception vector=0x000000000000000e error=0x0000000000000003';; \
	    4) expected='stack=IST1';; \
	  esac; \
	  $(PYTHON) tools/smoke.py --qemu "$(QEMU)" --disk "$(BUILD_DIR)/cet-fault-$$variant/images/tunix.img" \
	    --cpu "$(KVM_TEST_CPU)" --expect "$$expected" || exit 1; \
	done

# Every emulator suite shares the pinned local build, including recursive variants.
test-userspace test-user-irqs test-keyboard test-kvm test-kvm-monitor test-baseline \
benchmark test-platform test-faults test-interrupts test-xstate test-cet: check-qemu

# Public C ABI plus production timeout arithmetic (including overflow/sentinel edges).
test: $(BUILD_DIR)/tests/thread_abi_test

$(BUILD_DIR)/tests/thread_abi_test: tests/thread_abi_test.cpp userspace/include/pthread.h userspace/include/tunix/capability.h \
  userspace/include/tunix.h userspace/libc/thread_internal.hpp include/tunix/tls.h \
  include/tunix/abi.h include/tunix/tls_layout.hpp include/tunix/futex_hash.hpp \
  userspace/include/semaphore.h kernel/include/kernel/user_deadline.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -Iuserspace/include -Iinclude \
	  -Ikernel/include -fsanitize=undefined -fno-sanitize-recover=all "$<" -o "$@"
	$(CC) -std=c11 -Wall -Wextra -Werror -Iuserspace/include -Iinclude \
	  -x c -fsyntax-only -include pthread.h -include semaphore.h -include tunix/capability.h /dev/null

.PHONY: test-sync benchmark-userspace
SYNC_BENCH_VCPU_CPUS ?=
SYNC_BENCH_HELPER_CPUS ?=
SYNC_BENCH_REQUIRE_BACKEND ?= $(QEMU_WAIT_PROFILE)
benchmark-userspace: USER_TEST_CPUS = 2
benchmark-userspace: check-qemu
	$(MAKE) disk check-gpr BUILD_DIR="$(BUILD_DIR)/sync-benchmark" SELF_TESTS=0 SCHED_DEBUG=0 PERF_TESTS=1
	$(PYTHON) tools/sync_benchmark.py --disk "$(BUILD_DIR)/sync-benchmark/images/tunix.img" \
	  --cpu "$(USER_TEST_CPU)" --cpus "$(USER_TEST_CPUS)" \
	  $(if $(SYNC_BENCH_VCPU_CPUS),--vcpu-cpus "$(SYNC_BENCH_VCPU_CPUS)") \
	  $(if $(SYNC_BENCH_HELPER_CPUS),--helper-cpus "$(SYNC_BENCH_HELPER_CPUS)") \
	  --require-backend "$(SYNC_BENCH_REQUIRE_BACKEND)" \
	  --output "$(BUILD_DIR)/sync-benchmark/results-$(USER_TEST_CPUS)"

.PHONY: test-user-waits
# Actual optional instructions execute in bounded child probes on allowed CPUs.
test-user-waits: $(BUILD_DIR)/tests/user_wait_test
	$(BUILD_DIR)/tests/user_wait_test
$(BUILD_DIR)/tests/user_wait_test: tests/user_wait_test.cpp userspace/libc/wait_x86.S
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -pthread $^ -o "$@"

# Native CPL3 MWAITX qualification, including QMP KVM exit-count evidence.
.PHONY: test-mwaitx test-qemu-mwaitx
test-qemu-mwaitx: check-qemu
	$(PYTHON) qemu/tests/tunix-mwaitx.py "$(QEMU)"
test-mwaitx: test-qemu-mwaitx
	$(MAKE) disk check-gpr BUILD_DIR="$(BUILD_DIR)/mwaitx-test" BASH=0 SELF_TESTS=1
	$(PYTHON) tools/mwaitx_test.py --disk "$(BUILD_DIR)/mwaitx-test/images/tunix.img" \
	  --cpus "$(USER_TEST_CPUS)" --output "$(BUILD_DIR)/mwaitx-results-$(USER_TEST_CPUS)"

# Keep VM runs sequential: recursive builds rewrite their disk images.
.PHONY: test-thread-runtime
test-thread-runtime: check-qemu
	$(MAKE) test
	@for cpus in 1 4 16; do \
	  $(MAKE) test-userspace USER_TEST_CPUS=$$cpus || exit 1; \
	done
	$(MAKE) test-xstate
	$(MAKE) test-cet
	$(MAKE) disk check-gpr BUILD_DIR="$(BUILD_DIR)/thread-production" BASH=0 SELF_TESTS=0 SCHED_DEBUG=0 LOG_LEVEL=0
	$(PYTHON) tools/smoke.py --disk "$(BUILD_DIR)/thread-production/images/tunix.img" \
	  --cpus 4 --native-wait --timeout 60 --expect 'keytest: ready>' \
	  --require 'Hello world from userspace (ring 3)!'

# Production permission policy without kernel locks or synthetic user processes.
.PHONY: test-credentials
test: test-credentials
test-credentials: $(BUILD_DIR)/tests/credentials_test
	$(BUILD_DIR)/tests/credentials_test

$(BUILD_DIR)/tests/credentials_test: tests/credentials_test.cpp kernel/include/kernel/credentials.hpp include/tunix/abi.h
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -Iinclude -Ikernel/include \
	  -fsanitize=undefined -fno-sanitize-recover=all "$<" -o "$@"

.PHONY: benchmark-ipc
benchmark-ipc: USER_TEST_CPUS = 2
benchmark-ipc: check-qemu
	$(MAKE) disk check-gpr BUILD_DIR="$(BUILD_DIR)/ipc-benchmark" SELF_TESTS=0 SCHED_DEBUG=0 PERF_TESTS=1 IPC_BENCHMARK=1
	$(PYTHON) tools/ipc_benchmark.py --disk "$(BUILD_DIR)/ipc-benchmark/images/tunix.img" \
	  --cpus "$(USER_TEST_CPUS)" --output "$(BUILD_DIR)/ipc-benchmark/results-$(USER_TEST_CPUS)"

SCHED_COMPARE_CPUS ?= 2
SCHED_COMPARE_MEMORY ?= $(QEMU_MEMORY)
SCHED_COMPARE_SMT ?= 0
ifeq ($(filter $(SCHED_COMPARE_SMT),0 1),)
$(error SCHED_COMPARE_SMT must be 0 or 1)
endif
SCHED_COMPARE_REPEATS ?= 3
SCHED_COMPARE_OUTPUT ?= $(BUILD_DIR)/scheduler-baseline-$(SCHED_COMPARE_CPUS)
.PHONY: benchmark-scheduler-baseline test-qemu-affinity
benchmark-scheduler-baseline: check-qemu test-qemu-affinity
	$(MAKE) disk check-gpr BUILD_DIR="$(BUILD_DIR)/ipc-benchmark" SCHED_POLICY=fifo SELF_TESTS=0 SCHED_DEBUG=0 PERF_TESTS=1 IPC_BENCHMARK=1
	PYTHONDONTWRITEBYTECODE=1 $(PYTHON) tools/scheduler_compare.py --policy fifo --protect-ns 0 --label fifo-baseline \
	  --disk "$(BUILD_DIR)/ipc-benchmark/images/tunix.img" --cpus "$(SCHED_COMPARE_CPUS)" \
	  --repeats "$(SCHED_COMPARE_REPEATS)" --output "$(SCHED_COMPARE_OUTPUT)"

test: test-qemu-affinity
test-qemu-affinity:
	PYTHONDONTWRITEBYTECODE=1 $(PYTHON) tests/qemu_affinity_test.py

.PHONY: benchmark-scheduler test-scheduler-parser
benchmark-scheduler: check-qemu test-qemu-affinity test-cpu-topology test-scheduler-parser
	$(MAKE) disk check-gpr BUILD_DIR="$(BUILD_DIR)/scheduler-benchmark" SELF_TESTS=0 SCHED_DEBUG=0 PERF_TESTS=1 SCHED_BENCHMARK=1
	PYTHONDONTWRITEBYTECODE=1 $(PYTHON) tools/scheduler_compare.py --suite scheduler \
	  --memory "$(SCHED_COMPARE_MEMORY)" $(if $(filter 1,$(SCHED_COMPARE_SMT)),--smt) \
	  --policy $(if $(filter eevdf-shared,$(SCHED_POLICY)),eevdf-shared,$(if $(filter eevdf,$(SCHED_POLICY)),$(if $(filter 1,$(SCHED_LLC_ASSIST)),eevdf-llc,eevdf-local),fifo)) --label "$(SCHED_POLICY)" \
	  --protect-ns $(if $(filter eevdf eevdf-shared,$(SCHED_POLICY)),$(SCHED_PROTECT_NS),0) \
	  --disk "$(BUILD_DIR)/scheduler-benchmark/images/tunix.img" --cpus "$(SCHED_COMPARE_CPUS)" \
	  --repeats "$(SCHED_COMPARE_REPEATS)" --output "$(SCHED_COMPARE_OUTPUT)"

test: test-scheduler-parser
test-scheduler-parser:
	PYTHONDONTWRITEBYTECODE=1 $(PYTHON) tests/scheduler_parser_test.py

.PHONY: test-scheduler-model
test: test-scheduler-model test-scheduler-flow
.PHONY: test-scheduler-flow
test-scheduler-flow:
	PYTHONDONTWRITEBYTECODE=1 $(PYTHON) tests/scheduler_flow_test.py

test-scheduler-model: $(BUILD_DIR)/tests/realtime_policy_test $(BUILD_DIR)/tests/fair_queue_test $(BUILD_DIR)/tests/fair_account_test $(BUILD_DIR)/tests/fair_policy_test
	$(BUILD_DIR)/tests/realtime_policy_test
	$(BUILD_DIR)/tests/fair_queue_test
	$(BUILD_DIR)/tests/fair_account_test
	$(BUILD_DIR)/tests/fair_policy_test
	PYTHONDONTWRITEBYTECODE=1 $(PYTHON) tests/scheduler_model_test.py \
	  --queue-oracle "$(BUILD_DIR)/tests/fair_queue_test" \
	  --account-oracle "$(BUILD_DIR)/tests/fair_account_test" \
	  --policy-oracle "$(BUILD_DIR)/tests/fair_policy_test" --report "$(BUILD_DIR)/scheduler-model/results.json"

$(BUILD_DIR)/tests/realtime_policy_test: tests/realtime_policy_test.cpp kernel/proc/realtime_policy.cpp kernel/include/kernel/realtime_policy.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -Ikernel/include \
	  -fsanitize=address,undefined -fno-sanitize-recover=all \
	  tests/realtime_policy_test.cpp kernel/proc/realtime_policy.cpp -o "$@"

$(BUILD_DIR)/tests/fair_queue_test: tests/fair_queue_test.cpp kernel/proc/fair_queue.cpp kernel/include/kernel/fair_queue.hpp kernel/include/kernel/fair_ledger.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -Ikernel/include \
	  -fsanitize=address,undefined -fno-sanitize-recover=all \
	  tests/fair_queue_test.cpp kernel/proc/fair_queue.cpp -o "$@"

$(BUILD_DIR)/tests/fair_account_test: tests/fair_account_test.cpp kernel/proc/fair_account.cpp kernel/proc/fair_ledger.cpp kernel/include/kernel/fair_account.hpp kernel/include/kernel/fair_ledger.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -Ikernel/include \
	  -fsanitize=address,undefined -fno-sanitize-recover=all \
	  tests/fair_account_test.cpp kernel/proc/fair_account.cpp kernel/proc/fair_ledger.cpp -o "$@"

$(BUILD_DIR)/tests/fair_policy_test: tests/fair_policy_test.cpp kernel/proc/fair_policy.cpp kernel/proc/fair_account.cpp kernel/proc/fair_ledger.cpp kernel/proc/fair_queue.cpp kernel/include/kernel/fair_policy.hpp kernel/include/kernel/fair_account.hpp kernel/include/kernel/fair_queue.hpp kernel/include/kernel/fair_ledger.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -Ikernel/include -Iinclude \
	  -fsanitize=address,undefined -fno-sanitize-recover=all \
	  -DTUNIX_KEY_LATENCY_PROFILE=1 tests/fair_policy_test.cpp kernel/proc/fair_policy.cpp kernel/proc/fair_account.cpp kernel/proc/fair_ledger.cpp kernel/proc/fair_queue.cpp -o "$@"

.PHONY: test-cpu-topology
test: test-cpu-topology
test-cpu-topology: $(BUILD_DIR)/tests/cpu_topology_test
	$(BUILD_DIR)/tests/cpu_topology_test

$(BUILD_DIR)/tests/cpu_topology_test: tests/cpu_topology_test.cpp kernel/include/kernel/cpu_topology.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -Ikernel/include \
	  -fsanitize=address,undefined -fno-sanitize-recover=all "$<" -o "$@"

.PHONY: test-ram-copy
test: test-ram-copy
test-ram-copy: $(BUILD_DIR)/tests/ram_copy_test
	$(BUILD_DIR)/tests/ram_copy_test

$(BUILD_DIR)/tests/ram_copy_test: tests/ram_copy_test.cpp kernel/include/kernel/ram_copy.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -Ikernel/include \
	  -fsanitize=undefined -fno-sanitize-recover=all "$<" -o "$@"

.PHONY: test-scheduler-peers
test: test-scheduler-peers
test-scheduler-peers: $(BUILD_DIR)/tests/scheduler_peers_test
	$(BUILD_DIR)/tests/scheduler_peers_test

$(BUILD_DIR)/tests/scheduler_peers_test: tests/scheduler_peers_test.cpp kernel/include/kernel/scheduler_peers.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -Ikernel/include \
	  -fsanitize=undefined -fno-sanitize-recover=all "$<" -o "$@"

.PHONY: test-shared-scheduler
test: test-shared-scheduler
test-shared-scheduler: $(BUILD_DIR)/tests/shared_rates_test $(BUILD_DIR)/tests/shared_policy_test
	$(BUILD_DIR)/tests/shared_policy_test
	$(BUILD_DIR)/tests/shared_rates_test
	PYTHONDONTWRITEBYTECODE=1 $(PYTHON) tests/shared_rates_oracle_test.py "$(BUILD_DIR)/tests/shared_rates_test"

$(BUILD_DIR)/tests/shared_rates_test: tests/shared_rates_test.cpp kernel/proc/shared_rates.cpp kernel/include/kernel/shared_rates.hpp kernel/include/kernel/owned_array.hpp tests/hardware_heap.cpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -Ikernel/include \
	  -fsanitize=address,undefined -fno-sanitize-recover=all tests/shared_rates_test.cpp kernel/proc/shared_rates.cpp tests/hardware_heap.cpp -o "$@"


$(BUILD_DIR)/tests/shared_policy_test: tests/shared_policy_test.cpp kernel/proc/shared_policy.cpp kernel/proc/shared_rates.cpp kernel/include/kernel/shared_policy.hpp kernel/include/kernel/shared_rates.hpp kernel/include/kernel/cpu_bitmap.hpp kernel/include/kernel/owned_array.hpp tests/hardware_heap.cpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -Ikernel/include \
	  -fsanitize=address,undefined -fno-sanitize-recover=all tests/shared_policy_test.cpp kernel/proc/shared_policy.cpp kernel/proc/shared_rates.cpp tests/hardware_heap.cpp -o "$@"

.PHONY: test-scheduler-placement
test: test-scheduler-placement
test-scheduler-placement: $(BUILD_DIR)/tests/scheduler_placement_test
	$(BUILD_DIR)/tests/scheduler_placement_test

$(BUILD_DIR)/tests/scheduler_placement_test: tests/scheduler_placement_test.cpp kernel/include/kernel/scheduler_placement.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -Ikernel/include \
	  -fsanitize=address,undefined -fno-sanitize-recover=all "$<" -o "$@"

SCHED_QUALIFICATION_OUTPUT ?= $(BUILD_DIR)/scheduler-qualification
.PHONY: test-scheduler-smp
test-scheduler-smp: check-qemu
	$(PYTHON) tools/scheduler_qualification.py --policy "$(SCHED_POLICY)" \
	  --output "$(SCHED_QUALIFICATION_OUTPUT)"

.PHONY: test-queued-spinlock
# Explicit opt-in: sixteen spinning host threads overwhelm small development hosts.
test-queued-spinlock: $(BUILD_DIR)/tests/queued_spinlock_test
	$(BUILD_DIR)/tests/queued_spinlock_test

$(BUILD_DIR)/tests/queued_spinlock_test: tests/queued_spinlock_test.cpp kernel/include/kernel/queued_spinlock.hpp kernel/include/kernel/preempt.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -pthread -Ikernel/include \
	  -fsanitize=address,undefined -fno-sanitize-recover=all "$<" -o "$@"

.PHONY: test-task-budget
test: test-task-budget
test-task-budget: $(BUILD_DIR)/tests/task_budget_test
	$(BUILD_DIR)/tests/task_budget_test

$(BUILD_DIR)/tests/task_budget_test: tests/task_budget_test.cpp kernel/include/kernel/task_budget.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -pthread -Ikernel/include \
	  -fsanitize=address,undefined -fno-sanitize-recover=all "$<" -o "$@"

.PHONY: test-service-state
test: test-service-state
SERVICE_STATE_SOURCES := userspace/services/reference/protocol.cpp userspace/services/reference/state.cpp
SERVICE_STATE_OBJECTS := $(patsubst userspace/%.cpp,$(BUILD_DIR)/userspace/%.o,$(SERVICE_STATE_SOURCES))
-include $(SERVICE_STATE_OBJECTS:.o=.d)
test-service-state: $(BUILD_DIR)/tests/service_state_test $(SERVICE_STATE_OBJECTS)
	$(BUILD_DIR)/tests/service_state_test

.PHONY: test-device-contract
test: test-device-contract
test-device-contract: $(BUILD_DIR)/tests/device_contract_test $(BUILD_DIR)/kernel/device/contract.o
	$(BUILD_DIR)/tests/device_contract_test

$(BUILD_DIR)/tests/device_contract_test: tests/device_contract_test.cpp kernel/device/contract.cpp kernel/include/kernel/device_contract.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -Ikernel/include \
	  -fsanitize=address,undefined -fno-sanitize-recover=all \
	  tests/device_contract_test.cpp kernel/device/contract.cpp -o "$@"

.PHONY: test-device-admission
test: test-device-admission
DEVICE_ADMISSION_SOURCES := tests/device_admission_test.cpp tests/hardware_heap.cpp kernel/device/admission.cpp kernel/device/contract.cpp kernel/pci/catalog.cpp
test-device-admission: $(BUILD_DIR)/tests/device_admission_test $(BUILD_DIR)/kernel/device/admission.o
	$(BUILD_DIR)/tests/device_admission_test

$(BUILD_DIR)/tests/device_admission_test: $(DEVICE_ADMISSION_SOURCES) kernel/include/kernel/device_admission.hpp kernel/include/kernel/device_contract.hpp kernel/include/kernel/edu_policy.hpp kernel/include/kernel/rtl8169_policy.hpp include/tunix/hardware/rtl8169.hpp kernel/include/kernel/pci_catalog.hpp kernel/include/kernel/pci.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -Ikernel/include -Iinclude \
	  -fsanitize=address,undefined -fno-sanitize-recover=all $(DEVICE_ADMISSION_SOURCES) -o "$@"

.PHONY: test-service-execution
.PHONY: test-service-launch test-service-launch-uefi
test-service-launch: test-service-execution
test-service-launch-uefi: check-qemu
	$(MAKE) disk-uefi check-gpr BUILD_DIR="$(BUILD_DIR)/service-test" BASH=0 SELF_TESTS=1 SERVICE_TEST_WAIT="$(SERVICE_TEST_WAIT)"
	$(PYTHON) tools/smoke.py --disk "$(BUILD_DIR)/service-test/images/tunix-uefi.img" \
	  --accel "$(USER_TEST_ACCEL)" --cpu "$(USER_TEST_CPU)" --cpus "$(SERVICE_TEST_CPUS)" --memory "$(SERVICE_TEST_MEMORY)" --timeout 120 \
	  --uefi --ovmf-code "$(OVMF_CODE)" --ovmf-vars "$(OVMF_VARS)" \
	  $(if $(filter 1,$(USER_TEST_CPU_PM)),--cpu-pm) \
	  $(if $(SERVICE_TEST_VCPU_CPUS),--vcpu-cpus "$(SERVICE_TEST_VCPU_CPUS)" --helper-cpus "$(SERVICE_TEST_HELPER_CPUS)" --affinity-report "$(SERVICE_TEST_AFFINITY_REPORT)" --pin-checkpoint 'userspace: fork/COW/faults/wait passed' --pin-measurement-start 'service-execution: wait mode=') \
	  --expect 'keytest: ready>' \
	  --require 'service-launch: controlled context, fork/exec denial, limits and restart passed' \
	  --require 'userspace: process timers, signals, waits, threads and fork/exec retirement passed' \
	  --require 'userspace: combined event/FD wait, aliases and retirement passed' \
	  --require 'userspace: independent directional events and multi-word waits passed' \
	  --require 'userspace: 128-predicate event vectors and high-slot wake passed' \
	  --require 'userspace: asynchronous service dependencies, cancellation and loss passed' \
	  --require 'userspace: service wait profile $(SERVICE_TEST_WAIT) passed' \
	  --require 'userspace: bounded service execution passed' \
	  --require 'vfs: full-page replacement skips reads and preserves partial-page neighbors passed' \
	  --require 'vfs: range I/O, readahead retirement, publication and dirty throttling passed'
SERVICE_TEST_CPUS ?= 2
# OVMF + GRUB need headroom for the embedded test executables before kernel entry.
SERVICE_TEST_MEMORY ?= $(QEMU_MEMORY)
SERVICE_TEST_AFFINITY_REPORT ?= $(BUILD_DIR)/service-test/results/$(SERVICE_TEST_WAIT)-affinity.json
test-service-execution: check-qemu
	$(MAKE) disk check-gpr BUILD_DIR="$(BUILD_DIR)/service-test" BASH=0 SELF_TESTS=1 SERVICE_TEST_WAIT="$(SERVICE_TEST_WAIT)"
	$(PYTHON) tools/smoke.py --disk "$(BUILD_DIR)/service-test/images/tunix.img" \
	  --accel "$(USER_TEST_ACCEL)" --cpu "$(USER_TEST_CPU)" --cpus "$(SERVICE_TEST_CPUS)" --memory "$(SERVICE_TEST_MEMORY)" --timeout 120 \
	  $(if $(filter 1,$(USER_TEST_CPU_PM)),--cpu-pm) \
	  $(if $(SERVICE_TEST_VCPU_CPUS),--vcpu-cpus "$(SERVICE_TEST_VCPU_CPUS)" --helper-cpus "$(SERVICE_TEST_HELPER_CPUS)" --affinity-report "$(SERVICE_TEST_AFFINITY_REPORT)" --pin-checkpoint 'userspace: fork/COW/faults/wait passed' --pin-measurement-start 'service-execution: wait mode=') \
	  --expect-any 'service-execution: FAILED' \
	  --expect 'keytest: ready>' --require 'userspace: bounded service execution passed' \
	  --require 'vfs: full-page replacement skips reads and preserves partial-page neighbors passed' \
	  --require 'vfs: range I/O, readahead retirement, publication and dirty throttling passed' \
	  --require 'vfs: scoped dependency completion, device fairness and dirty-age admission passed' \
	  --require 'storage-profile: nested CPU/wall timing across parked threads passed' \
	  --require 'vfs: logical readahead cancellation and canonical range retry passed' \
	  --require 'vfs: dynamic descriptor OOM, sharded hits and hot/cold refault aging passed' \
	  --require 'vfs: shared-domain resident reads and concurrent ownership passed' \
	  --require 'vfs: cold write preparation batches reads and preserves fallback passed' \
	  --require 'vfs: full-page write preparation skips fills and preserves partial boundaries passed' \
	  --require 'userspace: combined event/FD wait, aliases and retirement passed' \
	  --require 'userspace: independent directional events and multi-word waits passed' \
	  --require 'userspace: asynchronous service dependencies, cancellation and loss passed' \
	  --require 'userspace: service binding allocation/rollback matrix passed' \
	  --require 'userspace: 128-predicate event vectors and high-slot wake passed' \
	  --require 'service-launch: controlled context, fork/exec denial, limits and restart passed' \
	  --require 'userspace: process timers, signals, waits, threads and fork/exec retirement passed' \
	  --require 'userspace: service client tokens/timeout/EINTR passed' \
	  --require 'userspace: service client unknown/restart passed' \
	  --require 'userspace: service client reply validation passed' \
	  --require 'userspace: service shared pools/lifecycle/retention passed' \
	  --require 'userspace: service inherited endpoint lifetime passed' \
	  --require 'userspace: service mixed-client progress passed' \
	  --require 'userspace: service setup failure rollback passed' \
	  --require 'userspace: service startup quota rollback passed' \
	  --require 'userspace: service wait profile $(SERVICE_TEST_WAIT) passed' \
	  --require 'userspace: demand paging/KPTI/ELF validation passed' \
	  --require 'userspace: CET return/store/WRSS enforcement passed' \
	  --require 'userspace: scoped services/recovery passed' --require 'userspace: shared rings passed'

$(BUILD_DIR)/tests/service_state_test: tests/service_state_test.cpp $(SERVICE_STATE_SOURCES) userspace/services/reference/protocol.hpp userspace/services/reference/state.hpp userspace/services/reference/dependency_path.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror \
	  -fsanitize=address,undefined -fno-sanitize-recover=all \
	  tests/service_state_test.cpp $(SERVICE_STATE_SOURCES) -o "$@"

.PHONY: test-id-index
test: test-id-index
test-id-index: $(BUILD_DIR)/tests/id_index_test
	$(BUILD_DIR)/tests/id_index_test

$(BUILD_DIR)/tests/id_index_test: tests/id_index_test.cpp kernel/include/kernel/id_index.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -pthread -Ikernel/include \
	  -fsanitize=address,undefined -fno-sanitize-recover=all "$<" -o "$@"

.PHONY: test-object-index
test: test-object-index
test-object-index: $(BUILD_DIR)/tests/object_index_test
	$(BUILD_DIR)/tests/object_index_test

$(BUILD_DIR)/tests/object_index_test: tests/object_index_test.cpp kernel/include/kernel/object_index.hpp include/tunix/internal/object_index.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -Ikernel/include \
	  -fsanitize=address,undefined -fno-sanitize-recover=all "$<" -o "$@"

.PHONY: test-fair-ledger
test: test-fair-ledger
test-fair-ledger: $(BUILD_DIR)/tests/fair_ledger_test
	$(BUILD_DIR)/tests/fair_ledger_test

$(BUILD_DIR)/tests/fair_ledger_test: tests/fair_ledger_test.cpp kernel/proc/fair_ledger.cpp kernel/proc/fair_account.cpp kernel/proc/fair_policy.cpp kernel/proc/fair_queue.cpp kernel/include/kernel/fair_ledger.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -Ikernel/include -Iinclude \
	  -fsanitize=address,undefined -fno-sanitize-recover=all \
	  tests/fair_ledger_test.cpp kernel/proc/fair_ledger.cpp kernel/proc/fair_account.cpp kernel/proc/fair_policy.cpp kernel/proc/fair_queue.cpp -o "$@"

.PHONY: test-libc-format
# Use the production C formatter, isolated behind its native sink interface.
# This native host harness requires the same x86-64-v3 ISA as userspace.
test-libc-format: $(BUILD_DIR)/tests/libc_format_test
	$(BUILD_DIR)/tests/libc_format_test
$(BUILD_DIR)/tests/libc_format_test: tests/libc_format_test.cpp $(USER_FORMAT_OBJECTS) userspace/libc/format_internal.h
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -fsanitize=address,undefined \
	  -fno-sanitize-recover=all "$<" $(USER_FORMAT_OBJECTS) -lm -o "$@"

.PHONY: test-libc-scan
test: test-libc-math
.PHONY: test-libc-math
test-libc-math: $(BUILD_DIR)/tests/libc_math_test
	$<
$(BUILD_DIR)/tests/libc_math_test: tests/libc_math_test.cpp $(USER_MATH_OBJECTS)
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -fsanitize=address,undefined \
	  -fno-sanitize-recover=all "$<" $(USER_MATH_OBJECTS) -ldl -lm -o "$@"
test-libc-scan: $(BUILD_DIR)/tests/libc_scan_test $(BUILD_DIR)/tests/libc_sscanf_test
	$(BUILD_DIR)/tests/libc_scan_test
	$(BUILD_DIR)/tests/libc_sscanf_test
$(BUILD_DIR)/tests/libc_sscanf_test: tests/libc_sscanf_test.cpp $(USER_SCAN_OBJECTS) $(USER_FORMAT_OBJECTS)
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -fsanitize=address,undefined \
	  -fno-sanitize-recover=all "$<" $(USER_SCAN_OBJECTS) $(USER_FORMAT_OBJECTS) -lm -o "$@"
$(BUILD_DIR)/tests/libc_scan_test: tests/libc_scan_test.cpp $(USER_SCAN_OBJECTS) $(USER_FORMAT_OBJECTS) userspace/libc/scan_internal.h
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -fsanitize=address,undefined \
	  -fno-sanitize-recover=all "$<" $(USER_SCAN_OBJECTS) $(USER_FORMAT_OBJECTS) -lm -o "$@"

.PHONY: test-libc-time
test: test-libc-time
test-libc-time: $(BUILD_DIR)/tests/libc_time_test
	$(BUILD_DIR)/tests/libc_time_test
$(BUILD_DIR)/tests/time-strftime.o: $(BUILD_DIR)/userspace/libc/upstream/musl/time/strftime.o
	@mkdir -p "$(@D)"
	$(CROSS)objcopy --redefine-sym strftime=tunix_test_strftime "$<" "$@"
$(BUILD_DIR)/tests/libc_time_test: tests/libc_time_test.cpp $(filter-out $(BUILD_DIR)/userspace/libc/upstream/musl/time/strftime.o,$(USER_TIME_OBJECTS)) $(BUILD_DIR)/tests/time-strftime.o
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror $^ -o "$@"

.PHONY: test-bash
test-bash:
	$(MAKE) disk check-gpr BUILD_DIR="$(BUILD_DIR)/bash-test" BASH=1 SELF_TESTS=1
	$(PYTHON) tools/smoke.py --disk "$(BUILD_DIR)/bash-test/images/tunix.img" --accel "$(USER_TEST_ACCEL)" --cpu "$(USER_TEST_CPU)" --cpus "$(USER_TEST_CPUS)" --timeout 120 --expect 'tunix$$ ' --require 'userspace: native Bash command suite passed'
	$(PYTHON) tools/keyboard_test.py --disk "$(BUILD_DIR)/bash-test/images/tunix.img" --accel "$(USER_TEST_ACCEL)" --cpu "$(USER_TEST_CPU)" --cpus "$(USER_TEST_CPUS)" --timeout 120 --bash

.PHONY: test-service-demo test-service-demo-uefi
SERVICE_DEMO_PERF ?= 0
test-service-demo test-service-demo-uefi: check-qemu
	$(MAKE) $(if $(filter test-service-demo-uefi,$@),disk-uefi,disk) check-gpr BUILD_DIR="$(BUILD_DIR)/service-demo" BASH=0 SERVICE_DEMO=1 SELF_TESTS=0 SCHED_DEBUG=0 PERF_TESTS="$(SERVICE_DEMO_PERF)"
	$(PYTHON) tools/smoke.py --disk "$(BUILD_DIR)/service-demo/images/tunix$(if $(filter test-service-demo-uefi,$@),-uefi).img" \
	  $(if $(filter test-service-demo-uefi,$@),--uefi --ovmf-code "$(OVMF_CODE)" --ovmf-vars "$(OVMF_VARS)") \
	  --accel "$(USER_TEST_ACCEL)" --cpu "$(USER_TEST_CPU)" --cpus "$(SERVICE_TEST_CPUS)" --memory "$(SERVICE_TEST_MEMORY)" --timeout 90 $(if $(filter 1,$(USER_TEST_CPU_PM)),--cpu-pm) \
	  --expect-any 'service-demo: FAILED' --expect-any 'userspace: FAILED' --expect 'keytest: ready>' \
	  --require 'service-demo: starting wait=AUTO self-tests=0' \
	  --require 'service-demo: copied passed requests=17 payload=1024' \
	  --require 'service-demo: shared passed requests=17 payload=65536' \
	  --require 'service-demo: clean shutdown workers=2 requests=34' \
	  --require 'service-demo: dependency chain passed' \
	  $(if $(filter 1,$(SERVICE_DEMO_PERF)),--require 'service-demo: dependency timing samples=32' --require 'service-demo: dependency queue samples=32') \
	  --require 'service-demo: passed' --require 'init: service demo exited cleanly'

SERVICE_BENCH_OUTPUT ?= $(BUILD_DIR)/service-benchmark/results
SERVICE_BENCH_VCPU_CPUS ?= 1,2
SERVICE_BENCH_HELPER_CPUS ?= 0,3
SERVICE_BENCH_REQUIRE_BACKEND ?= $(QEMU_WAIT_PROFILE)
.PHONY: benchmark-service
benchmark-service: check-qemu
	$(MAKE) disk check-gpr BUILD_DIR="$(BUILD_DIR)/service-benchmark" BASH=0 SELF_TESTS=0 SCHED_DEBUG=0 PERF_TESTS=1 SERVICE_BENCHMARK=1
	$(PYTHON) tools/service_benchmark.py --disk "$(BUILD_DIR)/service-benchmark/images/tunix.img" \
	  --output "$(SERVICE_BENCH_OUTPUT)" --vcpu-cpus "$(SERVICE_BENCH_VCPU_CPUS)" \
	  --helper-cpus "$(SERVICE_BENCH_HELPER_CPUS)" --require-backend "$(SERVICE_BENCH_REQUIRE_BACKEND)" \
	  --cpu "$(USER_TEST_CPU)"

# Short whole-chain screening; separate from the warmed throughput benchmark.
DEPENDENCY_WARM ?= 0
DEPENDENCY_BENCH_OUTPUT ?= $(BUILD_DIR)/dependency-benchmark/results
.PHONY: benchmark-dependency
benchmark-dependency: check-qemu
	$(MAKE) disk check-gpr BUILD_DIR="$(BUILD_DIR)/service-demo" BASH=0 SERVICE_DEMO=1 SELF_TESTS=0 SCHED_DEBUG=0 PERF_TESTS=1 DEPENDENCY_WARM="$(DEPENDENCY_WARM)"
	$(PYTHON) tools/service_benchmark.py --dependency --disk "$(BUILD_DIR)/service-demo/images/tunix.img" \
	  --output "$(DEPENDENCY_BENCH_OUTPUT)" --vcpu-cpus "$(SERVICE_BENCH_VCPU_CPUS)" \
	  --helper-cpus "$(SERVICE_BENCH_HELPER_CPUS)" --require-backend "$(SERVICE_BENCH_REQUIRE_BACKEND)" \
	  --cpu "$(USER_TEST_CPU)"

.PHONY: test-service-benchmark-runner
test: test-service-benchmark-runner
test-service-benchmark-runner:
	PYTHONDONTWRITEBYTECODE=1 $(PYTHON) tests/service_benchmark_test.py

.PHONY: test-pci
test: test-pci
test-pci: $(BUILD_DIR)/tests/pci_test
	$(BUILD_DIR)/tests/pci_test
$(BUILD_DIR)/tests/pci_test: tests/pci_test.cpp tests/hardware_heap.cpp kernel/pci/discovery.cpp kernel/firmware/io_tables.cpp kernel/device/contract.cpp kernel/include/kernel/pci.hpp kernel/include/kernel/io_firmware.hpp kernel/include/kernel/acpi.hpp kernel/include/kernel/device_contract.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -Ikernel/include \
	  -fsanitize=address,undefined -fno-sanitize-recover=all \
	  tests/pci_test.cpp tests/hardware_heap.cpp kernel/pci/discovery.cpp kernel/firmware/io_tables.cpp kernel/device/contract.cpp -o "$@"

.PHONY: test-pci-discovery test-pci-discovery-uefi test-pci-legacy
test-pci-discovery: check-qemu
	$(MAKE) disk check-gpr BUILD_DIR="$(BUILD_DIR)/pci-test" PCI_DISCOVERY=auto BASH=0 SELF_TESTS=0 SCHED_DEBUG=0
	$(PYTHON) tools/pci_test.py --disk "$(BUILD_DIR)/pci-test/images/tunix.img" --output "$(BUILD_DIR)/pci-test/results"
test-pci-discovery-uefi: check-qemu
	$(MAKE) disk-uefi check-gpr BUILD_DIR="$(BUILD_DIR)/pci-test" PCI_DISCOVERY=auto BASH=0 SELF_TESTS=0 SCHED_DEBUG=0
	$(PYTHON) tools/pci_test.py --uefi --ovmf-code "$(OVMF_CODE)" --ovmf-vars "$(OVMF_VARS)" --disk "$(BUILD_DIR)/pci-test/images/tunix-uefi.img" --output "$(BUILD_DIR)/pci-test/results"
test-pci-legacy: check-qemu
	$(MAKE) disk check-gpr BUILD_DIR="$(BUILD_DIR)/pci-legacy-test" PCI_DISCOVERY=legacy BASH=0 SELF_TESTS=0 SCHED_DEBUG=0
	$(PYTHON) tools/pci_test.py --transport CF8 --iommu none --disk "$(BUILD_DIR)/pci-legacy-test/images/tunix.img" --output "$(BUILD_DIR)/pci-legacy-test/results"

# Non-Q35 AUTO coverage: firmware roots and CF8 without any MCFG allocation.
.PHONY: test-pci-pc test-pci-pc-uefi
test-pci-pc: check-qemu
	$(MAKE) disk check-gpr BUILD_DIR="$(BUILD_DIR)/pci-test" PCI_DISCOVERY=auto BASH=0 SELF_TESTS=0 SCHED_DEBUG=0
	$(PYTHON) tools/pci_test.py --machine pc --transport CF8 --iommu none --disk "$(BUILD_DIR)/pci-test/images/tunix.img" --output "$(BUILD_DIR)/pci-test/results"
test-pci-pc-uefi: check-qemu
	$(MAKE) disk-uefi check-gpr BUILD_DIR="$(BUILD_DIR)/pci-test" PCI_DISCOVERY=auto BASH=0 SELF_TESTS=0 SCHED_DEBUG=0
	$(PYTHON) tools/pci_test.py --machine pc --transport CF8 --iommu none --uefi --ovmf-code "$(OVMF_CODE)" --ovmf-vars "$(OVMF_VARS)" --disk "$(BUILD_DIR)/pci-test/images/tunix-uefi.img" --output "$(BUILD_DIR)/pci-test/results"

.PHONY: test-acpi-resources
test: test-acpi-resources
test-acpi-resources: $(BUILD_DIR)/tests/acpi_resources_test
	$(BUILD_DIR)/tests/acpi_resources_test
$(BUILD_DIR)/tests/acpi_resources_test: tests/acpi_resources_test.cpp tests/hardware_heap.cpp kernel/firmware/root_resources.cpp kernel/device/contract.cpp kernel/include/kernel/acpi_namespace.hpp kernel/include/kernel/acpi_resources.hpp kernel/include/kernel/device_contract.hpp third_party/uacpi/include/uacpi/resources.h
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -Ikernel/include -Ithird_party/uacpi/include \
	  -fsanitize=address,undefined -fno-sanitize-recover=all \
	  tests/acpi_resources_test.cpp tests/hardware_heap.cpp kernel/firmware/root_resources.cpp kernel/device/contract.cpp -o "$@"

.PHONY: test-acpi-namespace test-acpi-namespace-uefi
test-acpi-namespace: check-qemu
	$(MAKE) disk check-gpr BUILD_DIR="$(BUILD_DIR)/acpi-namespace" ACPI_RUNTIME=0 ACPI_HARDWARE=0 ACPI_NAMESPACE=1 PCI_DISCOVERY=auto LOG_LEVEL=3 BASH=0 SELF_TESTS=0 SCHED_DEBUG=0
	PYTHONDONTWRITEBYTECODE=1 $(PYTHON) tools/pci_test.py --namespace --disk "$(BUILD_DIR)/acpi-namespace/images/tunix.img" --output "$(BUILD_DIR)/acpi-namespace/results"
	PYTHONDONTWRITEBYTECODE=1 $(PYTHON) tools/acpi_namespace_test.py --disk "$(BUILD_DIR)/acpi-namespace/images/tunix.img" --output "$(BUILD_DIR)/acpi-namespace/results"
test-acpi-namespace-uefi: check-qemu
	$(MAKE) disk-uefi check-gpr BUILD_DIR="$(BUILD_DIR)/acpi-namespace" ACPI_RUNTIME=0 ACPI_HARDWARE=0 ACPI_NAMESPACE=1 PCI_DISCOVERY=auto LOG_LEVEL=3 BASH=0 SELF_TESTS=0 SCHED_DEBUG=0
	PYTHONDONTWRITEBYTECODE=1 $(PYTHON) tools/pci_test.py --namespace --uefi --ovmf-code "$(OVMF_CODE)" --ovmf-vars "$(OVMF_VARS)" --disk "$(BUILD_DIR)/acpi-namespace/images/tunix-uefi.img" --output "$(BUILD_DIR)/acpi-namespace/results"
	PYTHONDONTWRITEBYTECODE=1 $(PYTHON) tools/acpi_namespace_test.py --uefi --ovmf-code "$(OVMF_CODE)" --ovmf-vars "$(OVMF_VARS)" --disk "$(BUILD_DIR)/acpi-namespace/images/tunix-uefi.img" --output "$(BUILD_DIR)/acpi-namespace/results"

.PHONY: test-device-resources
test: test-device-resources
test-device-resources: $(BUILD_DIR)/tests/device_resources_test
	$(BUILD_DIR)/tests/device_resources_test
$(BUILD_DIR)/tests/device_resources_test: tests/device_resources_test.cpp tests/hardware_heap.cpp kernel/include/kernel/acpi_event_budget.hpp kernel/device/resources.cpp kernel/device/contract.cpp kernel/include/kernel/device_resources.hpp kernel/include/kernel/device_ownership.hpp kernel/include/kernel/device_contract.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -Ikernel/include \
	  -fsanitize=address,undefined -fno-sanitize-recover=all \
	  tests/device_resources_test.cpp tests/hardware_heap.cpp kernel/device/resources.cpp kernel/device/contract.cpp -o "$@"

.PHONY: test-pci-resources
test: test-pci-resources
test-pci-resources: $(BUILD_DIR)/tests/pci_resources_test
	$(BUILD_DIR)/tests/pci_resources_test
$(BUILD_DIR)/tests/pci_resources_test: tests/pci_resources_test.cpp tests/hardware_heap.cpp kernel/pci/acquisition.cpp kernel/pci/catalog.cpp kernel/pci/resources.cpp kernel/pci/discovery.cpp kernel/device/contract.cpp kernel/include/kernel/pci_resources.hpp kernel/include/kernel/pci.hpp kernel/include/kernel/pci_acquisition.hpp kernel/include/kernel/pci_catalog.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -Ikernel/include \
	  -fsanitize=address,undefined -fno-sanitize-recover=all \
	  tests/pci_resources_test.cpp tests/hardware_heap.cpp kernel/pci/acquisition.cpp kernel/pci/catalog.cpp kernel/pci/resources.cpp kernel/pci/discovery.cpp kernel/device/contract.cpp -o "$@"

.PHONY: test-pci-acquisition test-pci-acquisition-uefi
test-pci-acquisition: check-qemu
	$(MAKE) disk check-gpr BUILD_DIR="$(BUILD_DIR)/pci-acquisition" ACPI_RUNTIME=0 ACPI_HARDWARE=0 ACPI_NAMESPACE=1 PCI_DISCOVERY=ecam PCI_RESOURCES=1 LOG_LEVEL=3 BASH=0 SELF_TESTS=0 SCHED_DEBUG=0
	PYTHONDONTWRITEBYTECODE=1 $(PYTHON) tools/pci_test.py --namespace --resources --disk "$(BUILD_DIR)/pci-acquisition/images/tunix.img" --output "$(BUILD_DIR)/pci-acquisition/results"
test-pci-acquisition-uefi: check-qemu
	$(MAKE) disk-uefi check-gpr BUILD_DIR="$(BUILD_DIR)/pci-acquisition" ACPI_RUNTIME=0 ACPI_HARDWARE=0 ACPI_NAMESPACE=1 PCI_DISCOVERY=ecam PCI_RESOURCES=1 LOG_LEVEL=3 BASH=0 SELF_TESTS=0 SCHED_DEBUG=0
	PYTHONDONTWRITEBYTECODE=1 $(PYTHON) tools/pci_test.py --namespace --resources --uefi --ovmf-code "$(OVMF_CODE)" --ovmf-vars "$(OVMF_VARS)" --disk "$(BUILD_DIR)/pci-acquisition/images/tunix-uefi.img" --output "$(BUILD_DIR)/pci-acquisition/results"

IOMMU_TEST_VENDOR ?= intel
IOMMU_TEST_INTEL_AW_BITS ?= 39
.PHONY: test-iommu-scope test-iommu test-iommu-uefi
test: test-iommu-scope
test-iommu-scope: $(BUILD_DIR)/tests/iommu_scope_test
	$(BUILD_DIR)/tests/iommu_scope_test
$(BUILD_DIR)/tests/iommu_scope_test: tests/iommu_scope_test.cpp tests/hardware_heap.cpp kernel/iommu/scope.cpp kernel/include/kernel/iommu_scope.hpp kernel/include/kernel/pci.hpp kernel/include/kernel/io_firmware.hpp kernel/include/kernel/device_event.hpp kernel/include/kernel/iommu_queue.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -Ikernel/include \
	  -fsanitize=address,undefined -fno-sanitize-recover=all \
	  tests/iommu_scope_test.cpp tests/hardware_heap.cpp kernel/iommu/scope.cpp -o "$@"
test-iommu: check-qemu
	$(MAKE) disk check-gpr BUILD_DIR="$(BUILD_DIR)/iommu" ACPI_NAMESPACE=1 PCI_DISCOVERY=ecam PCI_RESOURCES=1 IOMMU_LAB=1 BASH=0 SELF_TESTS=0 SCHED_DEBUG=0
	PYTHONDONTWRITEBYTECODE=1 $(PYTHON) tools/iommu_test.py --intel-aw-bits "$(IOMMU_TEST_INTEL_AW_BITS)" $(if $(filter 1,$(ACPI_HARDWARE)),--require-acpi-runtime) --vendor "$(IOMMU_TEST_VENDOR)" --disk "$(BUILD_DIR)/iommu/images/tunix.img" --output "$(BUILD_DIR)/iommu/results"
test-iommu-uefi: check-qemu
	$(MAKE) disk-uefi check-gpr BUILD_DIR="$(BUILD_DIR)/iommu" ACPI_NAMESPACE=1 PCI_DISCOVERY=ecam PCI_RESOURCES=1 IOMMU_LAB=1 BASH=0 SELF_TESTS=0 SCHED_DEBUG=0
	PYTHONDONTWRITEBYTECODE=1 $(PYTHON) tools/iommu_test.py --intel-aw-bits "$(IOMMU_TEST_INTEL_AW_BITS)" $(if $(filter 1,$(ACPI_HARDWARE)),--require-acpi-runtime) --vendor "$(IOMMU_TEST_VENDOR)" --uefi --ovmf-code "$(OVMF_CODE)" --ovmf-vars "$(OVMF_VARS)" --disk "$(BUILD_DIR)/iommu/images/tunix-uefi.img" --output "$(BUILD_DIR)/iommu/results"

# D4 requires the maintained fork's CFI/CFIS correction.
.PHONY: test-iommu-interrupts test-iommu-interrupts-uefi
test-iommu-interrupts: check-qemu
	$(MAKE) disk check-gpr BUILD_DIR="$(BUILD_DIR)/iommu-interrupts" ACPI_NAMESPACE=1 PCI_DISCOVERY=ecam PCI_RESOURCES=1 IOMMU_LAB=1 IOMMU_INTERRUPT_LAB=1 BASH=0 SELF_TESTS=0 SCHED_DEBUG=0
	PYTHONDONTWRITEBYTECODE=1 $(PYTHON) tools/iommu_test.py --intel-aw-bits "$(IOMMU_TEST_INTEL_AW_BITS)" $(if $(filter 1,$(ACPI_HARDWARE)),--require-acpi-runtime) --vendor "$(IOMMU_TEST_VENDOR)" --interrupts --trace --disk "$(BUILD_DIR)/iommu-interrupts/images/tunix.img" --output "$(BUILD_DIR)/iommu-interrupts/results"
test-iommu-interrupts-uefi: check-qemu
	$(MAKE) disk-uefi check-gpr BUILD_DIR="$(BUILD_DIR)/iommu-interrupts" ACPI_NAMESPACE=1 PCI_DISCOVERY=ecam PCI_RESOURCES=1 IOMMU_LAB=1 IOMMU_INTERRUPT_LAB=1 BASH=0 SELF_TESTS=0 SCHED_DEBUG=0
	PYTHONDONTWRITEBYTECODE=1 $(PYTHON) tools/iommu_test.py --intel-aw-bits "$(IOMMU_TEST_INTEL_AW_BITS)" $(if $(filter 1,$(ACPI_HARDWARE)),--require-acpi-runtime) --vendor "$(IOMMU_TEST_VENDOR)" --interrupts --trace --uefi --ovmf-code "$(OVMF_CODE)" --ovmf-vars "$(OVMF_VARS)" --disk "$(BUILD_DIR)/iommu-interrupts/images/tunix-uefi.img" --output "$(BUILD_DIR)/iommu-interrupts/results"

.PHONY: test-iommu-overflow test-iommu-overflow-uefi
test-iommu-overflow: check-qemu
	$(MAKE) disk check-gpr BUILD_DIR="$(BUILD_DIR)/iommu-overflow" ACPI_NAMESPACE=1 PCI_DISCOVERY=ecam PCI_RESOURCES=1 IOMMU_LAB=1 IOMMU_INTERRUPT_LAB=1 IOMMU_FAULT_OVERFLOW=1 BASH=0 SELF_TESTS=0 SCHED_DEBUG=0
	PYTHONDONTWRITEBYTECODE=1 $(PYTHON) tools/iommu_test.py --intel-aw-bits "$(IOMMU_TEST_INTEL_AW_BITS)" --vendor "$(IOMMU_TEST_VENDOR)" $(if $(filter 1,$(ACPI_HARDWARE)),--require-acpi-runtime) --interrupts --fault-overflow --disk "$(BUILD_DIR)/iommu-overflow/images/tunix.img" --output "$(BUILD_DIR)/iommu-overflow/results"
test-iommu-overflow-uefi: check-qemu
	$(MAKE) disk-uefi check-gpr BUILD_DIR="$(BUILD_DIR)/iommu-overflow" ACPI_NAMESPACE=1 PCI_DISCOVERY=ecam PCI_RESOURCES=1 IOMMU_LAB=1 IOMMU_INTERRUPT_LAB=1 IOMMU_FAULT_OVERFLOW=1 BASH=0 SELF_TESTS=0 SCHED_DEBUG=0
	PYTHONDONTWRITEBYTECODE=1 $(PYTHON) tools/iommu_test.py --intel-aw-bits "$(IOMMU_TEST_INTEL_AW_BITS)" --vendor "$(IOMMU_TEST_VENDOR)" $(if $(filter 1,$(ACPI_HARDWARE)),--require-acpi-runtime) --interrupts --fault-overflow --uefi --ovmf-code "$(OVMF_CODE)" --ovmf-vars "$(OVMF_VARS)" --disk "$(BUILD_DIR)/iommu-overflow/images/tunix-uefi.img" --output "$(BUILD_DIR)/iommu-overflow/results"

.PHONY: test-device-userspace test-device-userspace-uefi
test-device-userspace: check-qemu
	$(MAKE) disk check-gpr BUILD_DIR="$(BUILD_DIR)/device-user" ACPI_NAMESPACE=1 PCI_DISCOVERY=ecam PCI_RESOURCES=1 IOMMU_LAB=1 IOMMU_INTERRUPT_LAB=1 IOMMU_USER_LAB=1 BASH=0 SELF_TESTS=0 SCHED_DEBUG=0
	PYTHONDONTWRITEBYTECODE=1 $(PYTHON) tools/iommu_test.py --intel-aw-bits "$(IOMMU_TEST_INTEL_AW_BITS)" $(if $(filter 1,$(ACPI_HARDWARE)),--require-acpi-runtime) --vendor "$(IOMMU_TEST_VENDOR)" --interrupts --userspace --disk "$(BUILD_DIR)/device-user/images/tunix.img" --output "$(BUILD_DIR)/device-user/results"
test-device-userspace-uefi: check-qemu
	$(MAKE) disk-uefi check-gpr BUILD_DIR="$(BUILD_DIR)/device-user" ACPI_NAMESPACE=1 PCI_DISCOVERY=ecam PCI_RESOURCES=1 IOMMU_LAB=1 IOMMU_INTERRUPT_LAB=1 IOMMU_USER_LAB=1 BASH=0 SELF_TESTS=0 SCHED_DEBUG=0
	PYTHONDONTWRITEBYTECODE=1 $(PYTHON) tools/iommu_test.py --intel-aw-bits "$(IOMMU_TEST_INTEL_AW_BITS)" $(if $(filter 1,$(ACPI_HARDWARE)),--require-acpi-runtime) --vendor "$(IOMMU_TEST_VENDOR)" --interrupts --userspace --uefi --ovmf-code "$(OVMF_CODE)" --ovmf-vars "$(OVMF_VARS)" --disk "$(BUILD_DIR)/device-user/images/tunix-uefi.img" --output "$(BUILD_DIR)/device-user/results"

.PHONY: test-device-groups test-device-groups-uefi
test-device-groups: test-device-userspace
	PYTHONDONTWRITEBYTECODE=1 $(PYTHON) tools/iommu_test.py --intel-aw-bits "$(IOMMU_TEST_INTEL_AW_BITS)" --vendor "$(IOMMU_TEST_VENDOR)" $(if $(filter 1,$(ACPI_HARDWARE)),--require-acpi-runtime) --interrupts --userspace --group-denial --disk "$(BUILD_DIR)/device-user/images/tunix.img" --output "$(BUILD_DIR)/device-user/results"
test-device-groups-uefi: test-device-userspace-uefi
	PYTHONDONTWRITEBYTECODE=1 $(PYTHON) tools/iommu_test.py --intel-aw-bits "$(IOMMU_TEST_INTEL_AW_BITS)" --vendor "$(IOMMU_TEST_VENDOR)" $(if $(filter 1,$(ACPI_HARDWARE)),--require-acpi-runtime) --interrupts --userspace --group-denial --uefi --ovmf-code "$(OVMF_CODE)" --ovmf-vars "$(OVMF_VARS)" --disk "$(BUILD_DIR)/device-user/images/tunix-uefi.img" --output "$(BUILD_DIR)/device-user/results"

.PHONY: test-device-multifunction test-device-multifunction-uefi
test-device-multifunction: test-device-userspace
	PYTHONDONTWRITEBYTECODE=1 $(PYTHON) tools/iommu_test.py --intel-aw-bits "$(IOMMU_TEST_INTEL_AW_BITS)" --vendor "$(IOMMU_TEST_VENDOR)" --require-acpi-runtime --interrupts --userspace --multifunction --disk "$(BUILD_DIR)/device-user/images/tunix.img" --output "$(BUILD_DIR)/device-user/results"
test-device-multifunction-uefi: test-device-userspace-uefi
	PYTHONDONTWRITEBYTECODE=1 $(PYTHON) tools/iommu_test.py --intel-aw-bits "$(IOMMU_TEST_INTEL_AW_BITS)" --vendor "$(IOMMU_TEST_VENDOR)" --require-acpi-runtime --interrupts --userspace --multifunction --uefi --ovmf-code "$(OVMF_CODE)" --ovmf-vars "$(OVMF_VARS)" --disk "$(BUILD_DIR)/device-user/images/tunix-uefi.img" --output "$(BUILD_DIR)/device-user/results"

.PHONY: test-pci-group-fixture
test: test-pci-group-fixture test-iommu-queue-runner
test-pci-group-fixture:
	PYTHONDONTWRITEBYTECODE=1 $(PYTHON) tests/pci_group_fixture_test.py

.PHONY: test-iommu-queue-runner
test-iommu-queue-runner:
	PYTHONDONTWRITEBYTECODE=1 $(PYTHON) tests/iommu_queue_fixture_test.py

.PHONY: device-queue-images test-device-queue test-device-queue-uefi
device-queue-images: check-qemu
	$(MAKE) disk disk-uefi check-gpr BUILD_DIR="$(BUILD_DIR)/device-queue" ACPI_NAMESPACE=1 PCI_DISCOVERY=ecam PCI_RESOURCES=1 IOMMU_LAB=1 IOMMU_INTERRUPT_LAB=1 IOMMU_USER_LAB=1 IOMMU_QUEUE_TEST=1 BASH=0 SELF_TESTS=0 SCHED_DEBUG=0
test-device-queue: device-queue-images
	PYTHONDONTWRITEBYTECODE=1 $(PYTHON) tools/iommu_test.py --intel-aw-bits "$(IOMMU_TEST_INTEL_AW_BITS)" --vendor "$(IOMMU_TEST_VENDOR)" --require-acpi-runtime --interrupts --userspace --queue-pressure --timeout 180 --disk "$(BUILD_DIR)/device-queue/images/tunix.img" --output "$(BUILD_DIR)/device-queue/results"
test-device-queue-uefi: device-queue-images
	PYTHONDONTWRITEBYTECODE=1 $(PYTHON) tools/iommu_test.py --intel-aw-bits "$(IOMMU_TEST_INTEL_AW_BITS)" --vendor "$(IOMMU_TEST_VENDOR)" --require-acpi-runtime --interrupts --userspace --queue-pressure --timeout 180 --uefi --ovmf-code "$(OVMF_CODE)" --ovmf-vars "$(OVMF_VARS)" --disk "$(BUILD_DIR)/device-queue/images/tunix-uefi.img" --output "$(BUILD_DIR)/device-queue/results"

.PHONY: device-retirement-images test-device-retirement test-device-retirement-uefi test-device-invalidation-timeout test-device-invalidation-timeout-uefi
device-retirement-images: check-qemu
	$(MAKE) disk disk-uefi check-gpr BUILD_DIR="$(BUILD_DIR)/device-retirement" ACPI_NAMESPACE=1 PCI_DISCOVERY=ecam PCI_RESOURCES=1 IOMMU_LAB=1 IOMMU_INTERRUPT_LAB=1 IOMMU_USER_LAB=1 IOMMU_RETIRE_TEST=1 BASH=0 SELF_TESTS=0 SCHED_DEBUG=0
test-device-retirement: device-retirement-images
	PYTHONDONTWRITEBYTECODE=1 $(PYTHON) tools/iommu_test.py --intel-aw-bits "$(IOMMU_TEST_INTEL_AW_BITS)" --vendor "$(IOMMU_TEST_VENDOR)" $(if $(filter 1,$(ACPI_HARDWARE)),--require-acpi-runtime) --interrupts --userspace --retirement quarantine --timeout 180 --disk "$(BUILD_DIR)/device-retirement/images/tunix.img" --output "$(BUILD_DIR)/device-retirement/results"
test-device-retirement-uefi: device-retirement-images
	PYTHONDONTWRITEBYTECODE=1 $(PYTHON) tools/iommu_test.py --intel-aw-bits "$(IOMMU_TEST_INTEL_AW_BITS)" --vendor "$(IOMMU_TEST_VENDOR)" $(if $(filter 1,$(ACPI_HARDWARE)),--require-acpi-runtime) --interrupts --userspace --retirement quarantine --timeout 180 --uefi --ovmf-code "$(OVMF_CODE)" --ovmf-vars "$(OVMF_VARS)" --disk "$(BUILD_DIR)/device-retirement/images/tunix-uefi.img" --output "$(BUILD_DIR)/device-retirement/results"
.PHONY: test-service-device-quarantine test-service-device-quarantine-uefi
test-service-device-quarantine: device-retirement-images
	PYTHONDONTWRITEBYTECODE=1 $(PYTHON) tools/iommu_test.py --intel-aw-bits "$(IOMMU_TEST_INTEL_AW_BITS)" --vendor "$(IOMMU_TEST_VENDOR)" --require-acpi-runtime --interrupts --userspace --service-quarantine --timeout 180 --disk "$(BUILD_DIR)/device-retirement/images/tunix.img" --output "$(BUILD_DIR)/service-device-quarantine/results"
test-service-device-quarantine-uefi: device-retirement-images
	PYTHONDONTWRITEBYTECODE=1 $(PYTHON) tools/iommu_test.py --intel-aw-bits "$(IOMMU_TEST_INTEL_AW_BITS)" --vendor "$(IOMMU_TEST_VENDOR)" --require-acpi-runtime --interrupts --userspace --service-quarantine --timeout 180 --uefi --ovmf-code "$(OVMF_CODE)" --ovmf-vars "$(OVMF_VARS)" --disk "$(BUILD_DIR)/device-retirement/images/tunix-uefi.img" --output "$(BUILD_DIR)/service-device-quarantine/results"
test-device-invalidation-timeout: device-retirement-images
	PYTHONDONTWRITEBYTECODE=1 $(PYTHON) tools/iommu_test.py --intel-aw-bits "$(IOMMU_TEST_INTEL_AW_BITS)" --vendor "$(IOMMU_TEST_VENDOR)" $(if $(filter 1,$(ACPI_HARDWARE)),--require-acpi-runtime) --interrupts --userspace --retirement timeout --timeout 180 --disk "$(BUILD_DIR)/device-retirement/images/tunix.img" --output "$(BUILD_DIR)/device-retirement/results"
test-device-invalidation-timeout-uefi: device-retirement-images
	PYTHONDONTWRITEBYTECODE=1 $(PYTHON) tools/iommu_test.py --intel-aw-bits "$(IOMMU_TEST_INTEL_AW_BITS)" --vendor "$(IOMMU_TEST_VENDOR)" $(if $(filter 1,$(ACPI_HARDWARE)),--require-acpi-runtime) --interrupts --userspace --retirement timeout --timeout 180 --uefi --ovmf-code "$(OVMF_CODE)" --ovmf-vars "$(OVMF_VARS)" --disk "$(BUILD_DIR)/device-retirement/images/tunix-uefi.img" --output "$(BUILD_DIR)/device-retirement/results"

.PHONY: test-device-readback test-device-readback-uefi
test-device-readback: device-retirement-images
	PYTHONDONTWRITEBYTECODE=1 $(PYTHON) tools/iommu_test.py --intel-aw-bits "$(IOMMU_TEST_INTEL_AW_BITS)" --vendor "$(IOMMU_TEST_VENDOR)" $(if $(filter 1,$(ACPI_HARDWARE)),--require-acpi-runtime) --interrupts --userspace --retirement readback --timeout 180 --disk "$(BUILD_DIR)/device-retirement/images/tunix.img" --output "$(BUILD_DIR)/device-retirement/results"
test-device-readback-uefi: device-retirement-images
	PYTHONDONTWRITEBYTECODE=1 $(PYTHON) tools/iommu_test.py --intel-aw-bits "$(IOMMU_TEST_INTEL_AW_BITS)" --vendor "$(IOMMU_TEST_VENDOR)" $(if $(filter 1,$(ACPI_HARDWARE)),--require-acpi-runtime) --interrupts --userspace --retirement readback --timeout 180 --uefi --ovmf-code "$(OVMF_CODE)" --ovmf-vars "$(OVMF_VARS)" --disk "$(BUILD_DIR)/device-retirement/images/tunix-uefi.img" --output "$(BUILD_DIR)/device-retirement/results"

.PHONY: test-device-unit-containment test-device-unit-containment-uefi
test-device-unit-containment: device-retirement-images
	PYTHONDONTWRITEBYTECODE=1 $(PYTHON) tools/iommu_test.py --intel-aw-bits "$(IOMMU_TEST_INTEL_AW_BITS)" --vendor "$(IOMMU_TEST_VENDOR)" $(if $(filter 1,$(ACPI_HARDWARE)),--require-acpi-runtime) --interrupts --userspace --retirement overflow --timeout 180 --disk "$(BUILD_DIR)/device-retirement/images/tunix.img" --output "$(BUILD_DIR)/device-retirement/results"
test-device-unit-containment-uefi: device-retirement-images
	PYTHONDONTWRITEBYTECODE=1 $(PYTHON) tools/iommu_test.py --intel-aw-bits "$(IOMMU_TEST_INTEL_AW_BITS)" --vendor "$(IOMMU_TEST_VENDOR)" $(if $(filter 1,$(ACPI_HARDWARE)),--require-acpi-runtime) --interrupts --userspace --retirement overflow --timeout 180 --uefi --ovmf-code "$(OVMF_CODE)" --ovmf-vars "$(OVMF_VARS)" --disk "$(BUILD_DIR)/device-retirement/images/tunix-uefi.img" --output "$(BUILD_DIR)/device-retirement/results"

.PHONY: test-acpi-runtime test-acpi-runtime-uefi
test-acpi-runtime: check-qemu
	$(MAKE) disk check-gpr BUILD_DIR="$(BUILD_DIR)/acpi-runtime" ACPI_RUNTIME=1 ACPI_RUNTIME_TEST=1 ACPI_HARDWARE=0 LOG_LEVEL=3 BASH=0 SELF_TESTS=0 SCHED_DEBUG=0
	PYTHONDONTWRITEBYTECODE=1 $(PYTHON) tools/acpi_namespace_test.py --runtime --disk "$(BUILD_DIR)/acpi-runtime/images/tunix.img" --output "$(BUILD_DIR)/acpi-runtime/results"
test-acpi-runtime-uefi: check-qemu
	$(MAKE) disk-uefi check-gpr BUILD_DIR="$(BUILD_DIR)/acpi-runtime" ACPI_RUNTIME=1 ACPI_RUNTIME_TEST=1 ACPI_HARDWARE=0 LOG_LEVEL=3 BASH=0 SELF_TESTS=0 SCHED_DEBUG=0
	PYTHONDONTWRITEBYTECODE=1 $(PYTHON) tools/acpi_namespace_test.py --runtime --uefi --ovmf-code "$(OVMF_CODE)" --ovmf-vars "$(OVMF_VARS)" --disk "$(BUILD_DIR)/acpi-runtime/images/tunix-uefi.img" --output "$(BUILD_DIR)/acpi-runtime/results"

.PHONY: test-acpi-hardware test-acpi-hardware-uefi
test-acpi-hardware: check-qemu
	$(MAKE) disk check-gpr BUILD_DIR="$(BUILD_DIR)/acpi-hardware" ACPI_RUNTIME=1 ACPI_RUNTIME_TEST=1 ACPI_HARDWARE=1 LOG_LEVEL=3 BASH=0 SELF_TESTS=0 SCHED_DEBUG=0
	PYTHONDONTWRITEBYTECODE=1 $(PYTHON) tools/acpi_hardware_test.py --disk "$(BUILD_DIR)/acpi-hardware/images/tunix.img" --output "$(BUILD_DIR)/acpi-hardware/results"
test-acpi-hardware-uefi: check-qemu
	$(MAKE) disk-uefi check-gpr BUILD_DIR="$(BUILD_DIR)/acpi-hardware" ACPI_RUNTIME=1 ACPI_RUNTIME_TEST=1 ACPI_HARDWARE=1 LOG_LEVEL=3 BASH=0 SELF_TESTS=0 SCHED_DEBUG=0
	PYTHONDONTWRITEBYTECODE=1 $(PYTHON) tools/acpi_hardware_test.py --uefi --ovmf-code "$(OVMF_CODE)" --ovmf-vars "$(OVMF_VARS)" --disk "$(BUILD_DIR)/acpi-hardware/images/tunix-uefi.img" --output "$(BUILD_DIR)/acpi-hardware/results"

.PHONY: test-uacpi-registers
test: test-uacpi-registers
test-uacpi-registers: $(BUILD_DIR)/tests/uacpi_register_test
	$<
$(BUILD_DIR)/tests/uacpi_register_test: tests/uacpi_register_test.c tests/uacpi_table_test.c $(wildcard third_party/uacpi/source/*.c third_party/uacpi/include/uacpi/*.h third_party/uacpi/include/uacpi/internal/*.h)
	@mkdir -p "$(@D)"
	$(HOST_CC) -std=c11 -g -O1 -ffunction-sections -fdata-sections \
	  -fsanitize=address,undefined -fno-pie -no-pie -Ithird_party/uacpi/include \
	  tests/uacpi_register_test.c tests/uacpi_table_test.c -Wl,--gc-sections -o "$@"


.PHONY: test-acpi-storm test-acpi-storm-uefi
test-acpi-storm: check-qemu
	$(MAKE) disk check-gpr BUILD_DIR="$(BUILD_DIR)/acpi-storm" ACPI_RUNTIME=1 ACPI_RUNTIME_TEST=1 ACPI_HARDWARE=1 ACPI_STORM_TEST=1 BASH=0 SELF_TESTS=0 SCHED_DEBUG=0
	PYTHONDONTWRITEBYTECODE=1 $(PYTHON) tools/acpi_hardware_test.py --storm --disk "$(BUILD_DIR)/acpi-storm/images/tunix.img" --output "$(BUILD_DIR)/acpi-storm/results"
test-acpi-storm-uefi: check-qemu
	$(MAKE) disk-uefi check-gpr BUILD_DIR="$(BUILD_DIR)/acpi-storm" ACPI_RUNTIME=1 ACPI_RUNTIME_TEST=1 ACPI_HARDWARE=1 ACPI_STORM_TEST=1 BASH=0 SELF_TESTS=0 SCHED_DEBUG=0
	PYTHONDONTWRITEBYTECODE=1 $(PYTHON) tools/acpi_hardware_test.py --storm --uefi --ovmf-code "$(OVMF_CODE)" --ovmf-vars "$(OVMF_VARS)" --disk "$(BUILD_DIR)/acpi-storm/images/tunix-uefi.img" --output "$(BUILD_DIR)/acpi-storm/results"

.PHONY: test-pci-catalog
test: test-pci-catalog
test-pci-catalog: $(BUILD_DIR)/tests/pci_catalog_test
	$<
$(BUILD_DIR)/tests/pci_catalog_test: tests/pci_catalog_test.cpp tests/hardware_heap.cpp kernel/pci/catalog.cpp kernel/include/kernel/pci_catalog.hpp kernel/include/kernel/pci.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -Ikernel/include -fsanitize=address,undefined -fno-sanitize-recover=all tests/pci_catalog_test.cpp tests/hardware_heap.cpp kernel/pci/catalog.cpp -o "$@"

.PHONY: test-pci-resource-plan
test: test-pci-resource-plan
test-pci-resource-plan: $(BUILD_DIR)/tests/pci_resource_plan_test
	$<
$(BUILD_DIR)/tests/pci_resource_plan_test: tests/pci_resource_plan_test.cpp tests/hardware_heap.cpp kernel/pci/resource_plan.cpp kernel/device/resources.cpp kernel/device/contract.cpp kernel/include/kernel/pci_resource_plan.hpp kernel/include/kernel/device_resources.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -Ikernel/include -fsanitize=address,undefined -fno-sanitize-recover=all tests/pci_resource_plan_test.cpp tests/hardware_heap.cpp kernel/pci/resource_plan.cpp kernel/device/resources.cpp kernel/device/contract.cpp -o "$@"

.PHONY: test-iommu-takeover
test: test-iommu-takeover
test-iommu-takeover: $(BUILD_DIR)/tests/iommu_takeover_test
	$<
$(BUILD_DIR)/tests/iommu_takeover_test: tests/iommu_takeover_test.cpp tests/hardware_heap.cpp kernel/include/kernel/amd_iommu_control.hpp kernel/iommu/takeover.cpp kernel/iommu/scope.cpp kernel/pci/catalog.cpp kernel/include/kernel/iommu_takeover.hpp kernel/include/kernel/iommu_scope.hpp kernel/include/kernel/pci_catalog.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -Ikernel/include -fsanitize=address,undefined -fno-sanitize-recover=all tests/iommu_takeover_test.cpp tests/hardware_heap.cpp kernel/iommu/takeover.cpp kernel/iommu/scope.cpp kernel/pci/catalog.cpp -o "$@"

.PHONY: test-device-multi-unit test-device-multi-unit-uefi test-device-multi-queue test-device-multi-queue-uefi test-device-multi-overflow test-device-multi-overflow-uefi
test-device-multi-unit: test-device-userspace
	PYTHONDONTWRITEBYTECODE=1 $(PYTHON) tools/iommu_test.py --intel-aw-bits "$(IOMMU_TEST_INTEL_AW_BITS)" --vendor "$(IOMMU_TEST_VENDOR)" --require-acpi-runtime --interrupts --userspace --multi-unit --disk "$(BUILD_DIR)/device-user/images/tunix.img" --output "$(BUILD_DIR)/device-user/results"
test-device-multi-unit-uefi: test-device-userspace-uefi
	PYTHONDONTWRITEBYTECODE=1 $(PYTHON) tools/iommu_test.py --intel-aw-bits "$(IOMMU_TEST_INTEL_AW_BITS)" --vendor "$(IOMMU_TEST_VENDOR)" --require-acpi-runtime --interrupts --userspace --multi-unit --uefi --ovmf-code "$(OVMF_CODE)" --ovmf-vars "$(OVMF_VARS)" --disk "$(BUILD_DIR)/device-user/images/tunix-uefi.img" --output "$(BUILD_DIR)/device-user/results"
test-device-multi-queue: device-queue-images
	PYTHONDONTWRITEBYTECODE=1 $(PYTHON) tools/iommu_test.py --intel-aw-bits "$(IOMMU_TEST_INTEL_AW_BITS)" --vendor "$(IOMMU_TEST_VENDOR)" --require-acpi-runtime --interrupts --userspace --multi-unit --queue-pressure --timeout 180 --disk "$(BUILD_DIR)/device-queue/images/tunix.img" --output "$(BUILD_DIR)/device-queue/results"
test-device-multi-queue-uefi: device-queue-images
	PYTHONDONTWRITEBYTECODE=1 $(PYTHON) tools/iommu_test.py --intel-aw-bits "$(IOMMU_TEST_INTEL_AW_BITS)" --vendor "$(IOMMU_TEST_VENDOR)" --require-acpi-runtime --interrupts --userspace --multi-unit --queue-pressure --timeout 180 --uefi --ovmf-code "$(OVMF_CODE)" --ovmf-vars "$(OVMF_VARS)" --disk "$(BUILD_DIR)/device-queue/images/tunix-uefi.img" --output "$(BUILD_DIR)/device-queue/results"
test-device-multi-overflow: device-retirement-images
	PYTHONDONTWRITEBYTECODE=1 $(PYTHON) tools/iommu_test.py --intel-aw-bits "$(IOMMU_TEST_INTEL_AW_BITS)" --vendor "$(IOMMU_TEST_VENDOR)" --require-acpi-runtime --interrupts --userspace --multi-unit --retirement overflow --timeout 180 --disk "$(BUILD_DIR)/device-retirement/images/tunix.img" --output "$(BUILD_DIR)/device-retirement/results"
test-device-multi-overflow-uefi: device-retirement-images
	PYTHONDONTWRITEBYTECODE=1 $(PYTHON) tools/iommu_test.py --intel-aw-bits "$(IOMMU_TEST_INTEL_AW_BITS)" --vendor "$(IOMMU_TEST_VENDOR)" --require-acpi-runtime --interrupts --userspace --multi-unit --retirement overflow --timeout 180 --uefi --ovmf-code "$(OVMF_CODE)" --ovmf-vars "$(OVMF_VARS)" --disk "$(BUILD_DIR)/device-retirement/images/tunix-uefi.img" --output "$(BUILD_DIR)/device-retirement/results"

SERVICE_CRYPTO_TEST_OBJS := $(BUILD_DIR)/tests/monocypher.o $(BUILD_DIR)/tests/monocypher-ed25519.o
$(SERVICE_CRYPTO_TEST_OBJS): $(BUILD_DIR)/tests/%.o: third_party/monocypher/%.c third_party/monocypher/monocypher.h third_party/monocypher/monocypher-ed25519.h
	@mkdir -p "$(@D)"
	$(HOST_CC) -std=c11 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-omit-frame-pointer -c "$<" -o "$@"
$(BUILD_DIR)/tests/service_image_test: tests/service_image_test.cpp kernel/security/service_verify.cpp kernel/include/kernel/service_image.hpp $(SERVICE_CRYPTO_TEST_OBJS)
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-omit-frame-pointer -Ikernel/include -Ithird_party/monocypher tests/service_image_test.cpp kernel/security/service_verify.cpp $(SERVICE_CRYPTO_TEST_OBJS) -o "$@"
.PHONY: test-service-signing
test-service-signing: $(BUILD_DIR)/tests/service_image_test $(BUILD_DIR)/kernel/security/service_verify.o $(MONOCYPHER_OBJS)
	PYTHONDONTWRITEBYTECODE=1 $(PYTHON) tests/service_signing_test.py --verifier "$(BUILD_DIR)/tests/service_image_test" --work "$(BUILD_DIR)/tests/service-signing"
test: test-service-signing

# Fixed IDs are also consumed by the empty-store account bootstrap.
ACCOUNT_ID_HEADERS := include/tunix/internal/account_ids.hpp include/tunix/internal/account_ids.def
$(BUILD_DIR)/tests/service_policy_test $(BUILD_DIR)/tests/service_instance_test \
  $(BUILD_DIR)/tests/rtl8169_service_policy_test \
  $(BUILD_DIR)/tests/user_database_test $(BUILD_DIR)/tests/user_store_test \
  $(BUILD_DIR)/tests/user_auth_test $(BUILD_DIR)/tests/user_ssh_keys_test: $(ACCOUNT_ID_HEADERS)

SERVICE_POLICY_SOURCES := tests/service_policy_test.cpp tests/hardware_heap.cpp kernel/security/service_policy.cpp kernel/device/admission.cpp kernel/device/contract.cpp kernel/pci/catalog.cpp
$(BUILD_DIR)/tests/service_policy_test: $(SERVICE_POLICY_SOURCES) kernel/include/kernel/service_policy.hpp kernel/include/kernel/service_image.hpp kernel/include/kernel/device_admission.hpp kernel/include/kernel/device_contract.hpp kernel/include/kernel/edu_policy.hpp kernel/include/kernel/nic_policy.hpp include/tunix/e1000_queue_layout.hpp kernel/include/kernel/rtl8169_policy.hpp include/tunix/hardware/rtl8169.hpp kernel/include/kernel/pci_catalog.hpp kernel/include/kernel/pci.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O1 -g -Wall -Wextra -Werror -Ikernel/include -Iinclude \
	  -fsanitize=address,undefined -fno-sanitize-recover=all $(SERVICE_POLICY_SOURCES) -o "$@"
.PHONY: test-service-policy
test-service-policy: $(BUILD_DIR)/tests/service_policy_test $(BUILD_DIR)/kernel/security/service_policy.o
	$(BUILD_DIR)/tests/service_policy_test
test: test-service-policy

SERVICE_INSTANCE_SOURCES := tests/service_instance_test.cpp tests/hardware_heap.cpp kernel/security/service_instance.cpp kernel/security/service_policy.cpp kernel/device/admission.cpp kernel/device/contract.cpp kernel/pci/catalog.cpp
$(BUILD_DIR)/tests/service_instance_test: $(SERVICE_INSTANCE_SOURCES) kernel/include/kernel/service_instance.hpp kernel/include/kernel/service_device_identity.hpp kernel/include/kernel/service_policy.hpp kernel/include/kernel/service_image.hpp kernel/include/kernel/device_admission.hpp kernel/include/kernel/device_contract.hpp kernel/include/kernel/edu_policy.hpp kernel/include/kernel/nic_policy.hpp include/tunix/e1000_queue_layout.hpp kernel/include/kernel/rtl8169_policy.hpp include/tunix/hardware/rtl8169.hpp kernel/include/kernel/pci_catalog.hpp kernel/include/kernel/pci.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O1 -g -Wall -Wextra -Werror -Ikernel/include -Iinclude \
	  -fsanitize=address,undefined -fno-sanitize-recover=all $(SERVICE_INSTANCE_SOURCES) -o "$@"
.PHONY: test-service-instance
test-service-instance: $(BUILD_DIR)/tests/service_instance_test $(BUILD_DIR)/kernel/security/service_instance.o
	$(BUILD_DIR)/tests/service_instance_test
test: test-service-instance

.PHONY: service-image-build test-service-images test-service-images-uefi
service-image-build: check-qemu
	$(MAKE) kernel check-gpr BUILD_DIR="$(BUILD_DIR)/service-identity" BASH=0 SELF_TESTS=0 SCHED_DEBUG=0 SERVICE_DEMO=1
test-service-images: service-image-build
	PYTHONDONTWRITEBYTECODE=1 $(PYTHON) tools/service_image_test.py --kernel "$(BUILD_DIR)/service-identity/kernel/tunix.elf" --output "$(BUILD_DIR)/service-identity/results" --grub-dir "$(GRUB_DIR)"
test-service-images-uefi: service-image-build
	PYTHONDONTWRITEBYTECODE=1 $(PYTHON) tools/service_image_test.py --kernel "$(BUILD_DIR)/service-identity/kernel/tunix.elf" --output "$(BUILD_DIR)/service-identity/results" --uefi --ovmf-code "$(OVMF_CODE)" --ovmf-vars "$(OVMF_VARS)" --grub-efi-dir "$(GRUB_EFI_DIR)"

.PHONY: test-nic test-nic-uefi
NIC_TEST_FLAGS := ACPI_NAMESPACE=1 PCI_DISCOVERY=ecam PCI_RESOURCES=1 IOMMU_LAB=1 IOMMU_INTERRUPT_LAB=1 IOMMU_USER_LAB=1 NIC_LAB=1 BASH=0 SELF_TESTS=0 SCHED_DEBUG=0
test-nic: check-qemu
	$(MAKE) disk check-gpr BUILD_DIR="$(BUILD_DIR)/nic" $(NIC_TEST_FLAGS)
	PYTHONDONTWRITEBYTECODE=1 $(PYTHON) tools/nic_test.py --vendor "$(IOMMU_TEST_VENDOR)" --disk "$(BUILD_DIR)/nic/images/tunix.img" --output "$(BUILD_DIR)/nic/results"
test-nic-uefi: check-qemu
	$(MAKE) disk-uefi check-gpr BUILD_DIR="$(BUILD_DIR)/nic" $(NIC_TEST_FLAGS)
	PYTHONDONTWRITEBYTECODE=1 $(PYTHON) tools/nic_test.py --vendor "$(IOMMU_TEST_VENDOR)" --uefi --ovmf-code "$(OVMF_CODE)" --ovmf-vars "$(OVMF_VARS)" --disk "$(BUILD_DIR)/nic/images/tunix-uefi.img" --output "$(BUILD_DIR)/nic/results"

.PHONY: test-nic-protocol
test-nic-protocol: $(BUILD_DIR)/tests/nic_protocol_test
	$<
$(BUILD_DIR)/tests/nic_protocol_test: tests/nic_protocol_test.cpp data/driver-sdk/include/tunix/driver/protocol.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-omit-frame-pointer $< -o $@
test: test-nic-protocol

.PHONY: test-fw-cfg test-iommu-boot test-iommu-boot-uefi
test: test-fw-cfg
test-fw-cfg: $(BUILD_DIR)/tests/fw_cfg_test
	$(BUILD_DIR)/tests/fw_cfg_test
$(BUILD_DIR)/tests/fw_cfg_test: tests/fw_cfg_test.cpp kernel/firmware/fw_cfg.cpp kernel/include/kernel/fw_cfg.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -Ikernel/include \
	  -fsanitize=address,undefined -fno-sanitize-recover=all \
	  tests/fw_cfg_test.cpp kernel/firmware/fw_cfg.cpp -o "$@"
# No EDU/NIC fixtures or boot self-tests. Exercise the ordinary runtime image.
test-iommu-boot: check-qemu
	$(MAKE) disk check-gpr BUILD_DIR="$(BUILD_DIR)/iommu-boot" BASH=1 SELF_TESTS=0 SCHED_DEBUG=0 IOMMU_BOOT=1
	PYTHONDONTWRITEBYTECODE=1 $(PYTHON) tools/iommu_boot_test.py --vendor "$(IOMMU_TEST_VENDOR)" \
	  --disk "$(BUILD_DIR)/iommu-boot/images/tunix.img" --output "$(BUILD_DIR)/iommu-boot/results"
test-iommu-boot-uefi: check-qemu
	$(MAKE) disk-uefi check-gpr BUILD_DIR="$(BUILD_DIR)/iommu-boot" BASH=1 SELF_TESTS=0 SCHED_DEBUG=0 IOMMU_BOOT=1
	PYTHONDONTWRITEBYTECODE=1 $(PYTHON) tools/iommu_boot_test.py --vendor "$(IOMMU_TEST_VENDOR)" --uefi \
	  --ovmf-code "$(OVMF_CODE)" --ovmf-vars "$(OVMF_VARS)" \
	  --disk "$(BUILD_DIR)/iommu-boot/images/tunix-uefi.img" --output "$(BUILD_DIR)/iommu-boot/results"

# Independent ECAM roots and equal BDFs in segments 0/1. Both IOMMU vendors
# share these fixtures; use IOMMU_TEST_VENDOR=amd or intel, one VM at a time.
.PHONY: device-segment-images test-device-segments test-device-segments-uefi test-device-segment-queue test-device-segment-queue-uefi test-device-segment-overflow test-device-segment-overflow-uefi
device-segment-images: check-qemu
	$(MAKE) disk disk-uefi check-gpr BUILD_DIR="$(BUILD_DIR)/device-user" ACPI_NAMESPACE=1 PCI_DISCOVERY=ecam PCI_RESOURCES=1 IOMMU_LAB=1 IOMMU_INTERRUPT_LAB=1 IOMMU_USER_LAB=1 LOG_LEVEL=3 BASH=0 SELF_TESTS=0 SCHED_DEBUG=0
test-device-segments test-device-segments-uefi: device-segment-images
	PYTHONDONTWRITEBYTECODE=1 $(PYTHON) tools/iommu_test.py --intel-aw-bits "$(IOMMU_TEST_INTEL_AW_BITS)" --vendor "$(IOMMU_TEST_VENDOR)" --require-acpi-runtime --interrupts --userspace --multi-segment $(if $(filter %-uefi,$@),--uefi --ovmf-code "$(OVMF_CODE)" --ovmf-vars "$(OVMF_VARS)") --disk "$(BUILD_DIR)/device-user/images/tunix$(if $(filter %-uefi,$@),-uefi).img" --output "$(BUILD_DIR)/device-user/results"
test-device-segment-queue test-device-segment-queue-uefi: device-queue-images
	PYTHONDONTWRITEBYTECODE=1 $(PYTHON) tools/iommu_test.py --intel-aw-bits "$(IOMMU_TEST_INTEL_AW_BITS)" --vendor "$(IOMMU_TEST_VENDOR)" --require-acpi-runtime --interrupts --userspace --multi-segment --queue-pressure --timeout 180 $(if $(filter %-uefi,$@),--uefi --ovmf-code "$(OVMF_CODE)" --ovmf-vars "$(OVMF_VARS)") --disk "$(BUILD_DIR)/device-queue/images/tunix$(if $(filter %-uefi,$@),-uefi).img" --output "$(BUILD_DIR)/device-queue/results"
test-device-segment-overflow test-device-segment-overflow-uefi: device-retirement-images
	PYTHONDONTWRITEBYTECODE=1 $(PYTHON) tools/iommu_test.py --intel-aw-bits "$(IOMMU_TEST_INTEL_AW_BITS)" --vendor "$(IOMMU_TEST_VENDOR)" --require-acpi-runtime --interrupts --userspace --multi-segment --retirement overflow --timeout 180 $(if $(filter %-uefi,$@),--uefi --ovmf-code "$(OVMF_CODE)" --ovmf-vars "$(OVMF_VARS)") --disk "$(BUILD_DIR)/device-retirement/images/tunix$(if $(filter %-uefi,$@),-uefi).img" --output "$(BUILD_DIR)/device-retirement/results"

.PHONY: normal-nic-images test-nic-boot test-nic-boot-uefi
normal-nic-images: check-qemu
	$(MAKE) disk disk-uefi check-gpr BUILD_DIR="$(BUILD_DIR)/nic-boot" IOMMU_BOOT=1 IOMMU_LAB=0 IOMMU_USER_LAB=0 PCI_RESOURCES=0 NIC_LAB=0 NIC_BOOT_TEST=1 BASH=0 SELF_TESTS=0 SCHED_DEBUG=0
test-nic-boot test-nic-boot-uefi: normal-nic-images
	PYTHONDONTWRITEBYTECODE=1 $(PYTHON) tools/nic_test.py --normal --vendor "$(IOMMU_TEST_VENDOR)" $(if $(filter %-uefi,$@),--uefi --ovmf-code "$(OVMF_CODE)" --ovmf-vars "$(OVMF_VARS)") --disk "$(BUILD_DIR)/nic-boot/images/tunix$(if $(filter %-uefi,$@),-uefi).img" --output "$(BUILD_DIR)/nic-boot/results"

.PHONY: normal-nic-production-images test-nic-production test-nic-production-uefi
normal-nic-production-images: check-qemu
	$(MAKE) disk disk-uefi check-gpr BUILD_DIR="$(BUILD_DIR)/nic-production" IOMMU_BOOT=1 IOMMU_LAB=0 IOMMU_USER_LAB=0 PCI_RESOURCES=0 NIC_LAB=0 NIC_BOOT_TEST=0 BASH=1 SELF_TESTS=0 SCHED_DEBUG=0
test-nic-production test-nic-production-uefi: normal-nic-production-images
	PYTHONDONTWRITEBYTECODE=1 $(PYTHON) tools/nic_test.py --normal --interactive --vendor "$(IOMMU_TEST_VENDOR)" $(if $(filter %-uefi,$@),--uefi --ovmf-code "$(OVMF_CODE)" --ovmf-vars "$(OVMF_VARS)") --disk "$(BUILD_DIR)/nic-production/images/tunix$(if $(filter %-uefi,$@),-uefi).img" --output "$(BUILD_DIR)/nic-production/results"

.PHONY: test-acpi-ec-protocol
test: test-acpi-ec-protocol
test-acpi-ec-protocol: $(BUILD_DIR)/tests/acpi_ec_test $(BUILD_DIR)/kernel/firmware/ec_protocol.o
	"$(BUILD_DIR)/tests/acpi_ec_test"
$(BUILD_DIR)/tests/acpi_ec_test: tests/acpi_ec_test.cpp kernel/firmware/ec_protocol.cpp kernel/include/kernel/acpi_ec.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -g -O1 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-omit-frame-pointer -Ikernel/include tests/acpi_ec_test.cpp kernel/firmware/ec_protocol.cpp -o "$@"

.PHONY: test-pci-intx-policy test-acpi-ec test-acpi-ec-uefi acpi-ec-images
test: test-pci-intx-policy
test-pci-intx-policy: $(BUILD_DIR)/tests/pci_intx_test
	$<
$(BUILD_DIR)/tests/pci_intx_test: tests/pci_intx_test.cpp tests/hardware_heap.cpp kernel/pci/intx_policy.cpp kernel/irq/shared_handlers.cpp kernel/firmware/pci_intx_resources.cpp kernel/include/kernel/pci_intx.hpp kernel/include/kernel/irq_shared.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -g -O1 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-omit-frame-pointer -Ikernel/include -Ithird_party/uacpi/include tests/pci_intx_test.cpp tests/hardware_heap.cpp kernel/pci/intx_policy.cpp kernel/irq/shared_handlers.cpp kernel/firmware/pci_intx_resources.cpp -o "$@"
acpi-ec-images: check-qemu
	$(MAKE) disk disk-uefi check-gpr BUILD_DIR="$(BUILD_DIR)/ec" BASH=0 SELF_TESTS=0 SCHED_DEBUG=0 LOG_LEVEL=3
test-acpi-ec test-acpi-ec-uefi: acpi-ec-images
	PYTHONDONTWRITEBYTECODE=1 $(PYTHON) tools/acpi_ec_test.py --vendor "$(IOMMU_TEST_VENDOR)" $(if $(filter %-uefi,$@),--uefi --ovmf-code "$(OVMF_CODE)" --ovmf-vars "$(OVMF_VARS)") --disk "$(BUILD_DIR)/ec/images/tunix$(if $(filter %-uefi,$@),-uefi).img" --output "$(BUILD_DIR)/ec/results"

.PHONY: pci-intx-images test-pci-intx test-pci-intx-uefi
pci-intx-images: check-qemu
	$(MAKE) disk disk-uefi check-gpr BUILD_DIR="$(BUILD_DIR)/pci-intx" PCI_DISCOVERY=ecam PCI_RESOURCES=1 IOMMU_LAB=1 IOMMU_INTERRUPT_LAB=1 PCI_INTX_TEST=1 SELF_TESTS=0 SCHED_DEBUG=0 BASH=0 LOG_LEVEL=3
test-pci-intx test-pci-intx-uefi: pci-intx-images
	PYTHONDONTWRITEBYTECODE=1 $(PYTHON) tools/iommu_test.py --intel-aw-bits "$(IOMMU_TEST_INTEL_AW_BITS)" --intx --interrupts --require-acpi-runtime --vendor "$(IOMMU_TEST_VENDOR)" $(if $(filter %-uefi,$@),--uefi --ovmf-code "$(OVMF_CODE)" --ovmf-vars "$(OVMF_VARS)") --disk "$(BUILD_DIR)/pci-intx/images/tunix$(if $(filter %-uefi,$@),-uefi).img" --output "$(BUILD_DIR)/pci-intx/results"

.PHONY: test-pci-allocation
test: test-pci-allocation
test-pci-allocation: $(BUILD_DIR)/tests/pci_allocation_test $(BUILD_DIR)/kernel/pci/allocation.o
	"$(BUILD_DIR)/tests/pci_allocation_test"
$(BUILD_DIR)/tests/pci_allocation_test: tests/pci_allocation_test.cpp tests/hardware_heap.cpp kernel/pci/allocation.cpp kernel/device/contract.cpp kernel/include/kernel/pci_allocation.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -g -O1 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-omit-frame-pointer -Ikernel/include tests/pci_allocation_test.cpp tests/hardware_heap.cpp kernel/pci/allocation.cpp kernel/device/contract.cpp -o "$@"

.PHONY: test-pci-allocation-io pci-allocation-images test-pci-boot-allocation test-pci-boot-allocation-uefi
test: test-pci-allocation-io
test-pci-allocation-io: $(BUILD_DIR)/tests/pci_allocation_io_test $(BUILD_DIR)/kernel/pci/allocation_io.o
	"$(BUILD_DIR)/tests/pci_allocation_io_test"
$(BUILD_DIR)/tests/pci_allocation_io_test: tests/pci_allocation_io_test.cpp tests/hardware_heap.cpp kernel/pci/allocation_io.cpp kernel/pci/allocation.cpp kernel/device/contract.cpp kernel/include/kernel/pci_allocation.hpp kernel/include/kernel/pci_allocation_io.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -g -O1 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-omit-frame-pointer -Ikernel/include tests/pci_allocation_io_test.cpp tests/hardware_heap.cpp kernel/pci/allocation_io.cpp kernel/pci/allocation.cpp kernel/device/contract.cpp -o "$@"
pci-allocation-images: check-qemu
	$(MAKE) disk disk-uefi check-gpr BUILD_DIR="$(BUILD_DIR)/pci-allocation" PCI_BOOT_ALLOCATE=1 IOMMU_BOOT=0 BASH=0 SELF_TESTS=0 SCHED_DEBUG=0 LOG_LEVEL=3
test-pci-boot-allocation test-pci-boot-allocation-uefi: pci-allocation-images
	PYTHONDONTWRITEBYTECODE=1 $(PYTHON) tools/pci_allocation_test.py --vendor "$(IOMMU_TEST_VENDOR)" $(if $(filter %-uefi,$@),--uefi --ovmf-code "$(OVMF_CODE)" --ovmf-vars "$(OVMF_VARS)") --disk "$(BUILD_DIR)/pci-allocation/images/tunix$(if $(filter %-uefi,$@),-uefi).img" --output "$(BUILD_DIR)/pci-allocation/results"

# Storage protocol helpers are shared with the kernel; no disk or device access.
.PHONY: test-block test-ahci-protocol
test: test-block test-ahci-protocol

test-block: $(BUILD_DIR)/tests/block_test $(BUILD_DIR)/kernel/block/request.o $(BUILD_DIR)/kernel/block/queue.o
	$(BUILD_DIR)/tests/block_test

test-ahci-protocol: $(BUILD_DIR)/tests/ahci_protocol_test $(BUILD_DIR)/kernel/drivers/ahci_protocol.o
	$(BUILD_DIR)/tests/ahci_protocol_test

$(BUILD_DIR)/tests/block_test: tests/block_test.cpp kernel/block/request.cpp kernel/block/queue.cpp kernel/include/kernel/block.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-pie -no-pie -Ikernel/include tests/block_test.cpp kernel/block/request.cpp kernel/block/queue.cpp -o "$@"

$(BUILD_DIR)/tests/ahci_protocol_test: tests/ahci_protocol_test.cpp kernel/drivers/ahci_protocol.cpp kernel/block/request.cpp kernel/include/kernel/ahci_protocol.hpp kernel/include/kernel/block.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-pie -no-pie -Ikernel/include tests/ahci_protocol_test.cpp kernel/drivers/ahci_protocol.cpp kernel/block/request.cpp -o "$@"

.PHONY: test-block-device ahci-images test-ahci test-ahci-uefi
test: test-block-device
test-block-device: $(BUILD_DIR)/tests/block_device_test $(BUILD_DIR)/kernel/block/device.o
	$(BUILD_DIR)/tests/block_device_test
$(BUILD_DIR)/tests/block_device_test: tests/block_device_test.cpp tests/hardware_heap.cpp kernel/block/device.cpp kernel/block/request.cpp kernel/block/queue.cpp kernel/include/kernel/block.hpp kernel/include/kernel/block_device.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-pie -no-pie -Iinclude -Ikernel/include tests/block_device_test.cpp tests/hardware_heap.cpp kernel/block/device.cpp kernel/block/request.cpp kernel/block/queue.cpp -o "$@"

ahci-images: check-qemu
	$(MAKE) disk disk-uefi check-gpr BUILD_DIR="$(BUILD_DIR)/ahci" AHCI_BOOT=1 AHCI_TEST=1 IOMMU_BOOT=1 IOMMU_LAB=0 IOMMU_USER_LAB=0 PCI_RESOURCES=0 BASH=0 SELF_TESTS=0 SCHED_DEBUG=0
# Profiles are sequential. Mixed ownership uses device-runtime fault intake;
# storage-only profiles also qualify the platform consumer without NIC bindings.
test-ahci test-ahci-uefi: ahci-images
	@set -e; for profile in normal io-error timeout iommu-fault requester-fault flush-error group-denied; do \
	  PYTHONDONTWRITEBYTECODE=1 $(PYTHON) tools/ahci_test.py --vendor "$(IOMMU_TEST_VENDOR)" --profile "$$profile" --nic \
	    $(if $(filter %-uefi,$@),--uefi --ovmf-code "$(OVMF_CODE)" --ovmf-vars "$(OVMF_VARS)") \
	    --disk "$(BUILD_DIR)/ahci/images/tunix$(if $(filter %-uefi,$@),-uefi).img" --output "$(BUILD_DIR)/ahci/results"; \
	done
	@set -e; for profile in normal requester-fault iommu-fault; do \
	  extra=; if [ "$$profile" = normal ]; then extra=--slow-flush; fi; \
	  PYTHONDONTWRITEBYTECODE=1 $(PYTHON) tools/ahci_test.py --vendor "$(IOMMU_TEST_VENDOR)" --profile "$$profile" $$extra \
	    $(if $(filter %-uefi,$@),--uefi --ovmf-code "$(OVMF_CODE)" --ovmf-vars "$(OVMF_VARS)") \
	    --disk "$(BUILD_DIR)/ahci/images/tunix$(if $(filter %-uefi,$@),-uefi).img" --output "$(BUILD_DIR)/ahci/results"; \
	done

.PHONY: test-vfs-path
test: test-vfs-path
test-vfs-path: $(BUILD_DIR)/tests/vfs_path_test $(BUILD_DIR)/kernel/fs/path.o
	$(BUILD_DIR)/tests/vfs_path_test
$(BUILD_DIR)/tests/vfs_path_test: tests/vfs_path_test.cpp kernel/fs/path.cpp kernel/include/kernel/vfs_path.hpp kernel/include/kernel/vfs_nodes.hpp kernel/include/kernel/vfs.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O1 -g -Wall -Wextra -Werror -pthread -fsanitize=address,undefined -fno-pie -no-pie -Ikernel/include -Iinclude tests/vfs_path_test.cpp kernel/fs/path.cpp -o "$@"

.PHONY: test-partition
test: test-partition
test-partition: $(BUILD_DIR)/tests/partition_test $(BUILD_DIR)/kernel/block/partition.o $(BUILD_DIR)/kernel/fs/partition_view.o
	$(PYTHON) tools/partition_fixture.py "$(BUILD_DIR)/tests/partitions"
	"$(BUILD_DIR)/tests/partition_test" "$(BUILD_DIR)/tests/partitions"
$(BUILD_DIR)/tests/partition_test: tests/partition_test.cpp tests/hardware_heap.cpp tests/partition_fixture.hpp kernel/block/partition.cpp kernel/include/kernel/partition.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-pie -no-pie -Ikernel/include tests/partition_test.cpp tests/hardware_heap.cpp kernel/block/partition.cpp -o "$@"

.PHONY: test-partition-io test-partition-io-uefi
test-partition-io test-partition-io-uefi: ahci-images
	PYTHONDONTWRITEBYTECODE=1 $(PYTHON) tools/ahci_test.py --vendor "$(IOMMU_TEST_VENDOR)" --profile partitions --nic \
	  $(if $(filter %-uefi,$@),--uefi --ovmf-code "$(OVMF_CODE)" --ovmf-vars "$(OVMF_VARS)") \
	  --disk "$(BUILD_DIR)/ahci/images/tunix$(if $(filter %-uefi,$@),-uefi).img" --output "$(BUILD_DIR)/partition/results"

# Optional independent interoperability check; requires util-linux sfdisk.
.PHONY: test-partition-tools
test-partition-tools: $(BUILD_DIR)/tests/partition_test
	PYTHONDONTWRITEBYTECODE=1 $(PYTHON) tools/partition_interop_test.py \
	  --test "$(BUILD_DIR)/tests/partition_test" --output "$(BUILD_DIR)/partition/tools"

.PHONY: test-media-gate
test: test-media-gate
test-media-gate: $(BUILD_DIR)/tests/media_gate_test $(BUILD_DIR)/kernel/block/request.o
	"$(BUILD_DIR)/tests/media_gate_test"
$(BUILD_DIR)/tests/media_gate_test: tests/media_gate_test.cpp kernel/block/request.cpp kernel/include/kernel/block.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O1 -g -Wall -Wextra -Werror -pthread -fsanitize=address,undefined -fno-pie -no-pie -Ikernel/include tests/media_gate_test.cpp kernel/block/request.cpp -o "$@"

.PHONY: test-fat32
test-fat32: $(BUILD_DIR)/tests/fat32_test $(BUILD_DIR)/kernel/fs/fat32.o $(BUILD_DIR)/kernel/fs/fat32_vfs.o
	PYTHONDONTWRITEBYTECODE=1 $(PYTHON) tools/fat32_fixture.py "$(BUILD_DIR)/tests/fat32"
	"$(BUILD_DIR)/tests/fat32_test" "$(BUILD_DIR)/tests/fat32/fat32.raw"
$(BUILD_DIR)/tests/fat32_test: tests/fat32_test.cpp kernel/fs/fat32.cpp kernel/include/kernel/fat32.hpp kernel/include/kernel/partition.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-pie -no-pie -Ikernel/include -Iinclude tests/fat32_test.cpp kernel/fs/fat32.cpp -o "$@"

.PHONY: fat32-images test-fat32-io test-fat32-io-uefi
fat32-images: check-qemu
	$(MAKE) disk disk-uefi check-gpr BUILD_DIR="$(BUILD_DIR)/fat32" FAT32_TEST=1 AHCI_BOOT=1 AHCI_TEST=1 IOMMU_BOOT=1 IOMMU_LAB=0 IOMMU_USER_LAB=0 PCI_RESOURCES=0 BASH=0 SELF_TESTS=0 SCHED_DEBUG=0
test-fat32-io test-fat32-io-uefi: fat32-images
	PYTHONDONTWRITEBYTECODE=1 $(PYTHON) tools/ahci_test.py --vendor "$(IOMMU_TEST_VENDOR)" --profile fat32 --nic \
	  $(if $(filter %-uefi,$@),--uefi --ovmf-code "$(OVMF_CODE)" --ovmf-vars "$(OVMF_VARS)") \
	  --disk "$(BUILD_DIR)/fat32/images/tunix$(if $(filter %-uefi,$@),-uefi).img" --output "$(BUILD_DIR)/fat32/results"

# Compile the shared ext2/ext4 engine once under both sanitizers. The
# unsanitized large-file benchmark below consumes the same source list.
EXT_FS_SOURCES := $(addprefix kernel/fs/,ext2.cpp ext2_index.cpp ext2_hash.cpp ext2_htree.cpp \
    posix_acl.cpp ext_attributes.cpp ext2_mutation.cpp ext2_index_mutation.cpp ext4.cpp ext4_crc.cpp ext4_read.cpp \
    ext4_mutation.cpp ext4_extents.cpp ext4_placement.cpp ext4_journal.cpp ext4_fast_commit.cpp)
EXT_FS_HEADERS := $(wildcard kernel/include/kernel/ext[24]*.hpp) kernel/include/kernel/posix_acl.hpp \
    kernel/include/kernel/ext_bitmap.hpp kernel/include/kernel/file_layout.hpp \
    include/tunix/file_attributes.h include/tunix/fiemap.h kernel/include/kernel/file_extents.hpp \
    include/tunix/file_range.h include/tunix/xattr.h kernel/include/kernel/xattr.hpp
EXT_FS_OBJECTS := $(patsubst kernel/fs/%.cpp,$(BUILD_DIR)/tests/ext-fs/%.o,$(EXT_FS_SOURCES))
EXT_FS_TESTS := $(addprefix $(BUILD_DIR)/tests/,ext2_test ext2_mutation_test ext2_index_test \
    ext2_concurrency_test ext4_test ext4_ranges_test ext4_wide_test ext4_placement_test)
EXT_FS_FLAGS := -std=c++20 -O1 -g -Wall -Wextra -Werror -pthread -Ikernel/include -Iinclude \
    -fno-pie -fsanitize=address,undefined -fno-sanitize-recover=all

-include $(EXT_FS_OBJECTS:.o=.d)
$(BUILD_DIR)/tests/ext-fs/%.o: kernel/fs/%.cpp mk/tests.mk
	@mkdir -p "$(@D)"
	$(HOST_CXX) $(EXT_FS_FLAGS) -MMD -MP -c "$<" -o "$@"
$(BUILD_DIR)/tests/ext4_test $(BUILD_DIR)/tests/ext4_ranges_test: tests/ext4_disk.hpp
$(EXT_FS_TESTS): $(BUILD_DIR)/tests/%: tests/%.cpp $(EXT_FS_OBJECTS) $(EXT_FS_HEADERS)
	$(HOST_CXX) $(EXT_FS_FLAGS) -no-pie $(filter %.cpp,$^) $(EXT_FS_OBJECTS) -o "$@"

.PHONY: test-ext2
test-ext2: $(BUILD_DIR)/tests/ext2_test $(BUILD_DIR)/kernel/fs/ext2.o $(BUILD_DIR)/kernel/fs/posix_acl.o
	PYTHONDONTWRITEBYTECODE=1 $(PYTHON) tools/ext2_fixture.py "$(BUILD_DIR)/tests/ext2"
	@set -e; for block in 1024 2048 4096 128; do "$(BUILD_DIR)/tests/ext2_test" "$(BUILD_DIR)/tests/ext2/$$block/ext2.raw"; done

.PHONY: ext2-images test-ext2-io test-ext2-io-uefi
ext2-images: check-qemu
	$(MAKE) disk disk-uefi check-gpr BUILD_DIR="$(BUILD_DIR)/ext2" EXT2_TEST=1 AHCI_BOOT=1 AHCI_TEST=1 IOMMU_BOOT=1 IOMMU_LAB=0 IOMMU_USER_LAB=0 PCI_RESOURCES=0 BASH=0 SELF_TESTS=0 SCHED_DEBUG=0
test-ext2-io test-ext2-io-uefi: ext2-images
	PYTHONDONTWRITEBYTECODE=1 $(PYTHON) tools/ahci_test.py --vendor "$(IOMMU_TEST_VENDOR)" --profile ext2 $(if $(filter 1,$(EXT2_INDEXED)),--ext2-indexed) --nic \
	  $(if $(filter %-uefi,$@),--uefi --ovmf-code "$(OVMF_CODE)" --ovmf-vars "$(OVMF_VARS)") \
	  --disk "$(BUILD_DIR)/ext2/images/tunix$(if $(filter %-uefi,$@),-uefi).img" --output "$(BUILD_DIR)/ext2/results"

.PHONY: test-posix-acl
test: test-posix-acl
test-posix-acl: $(BUILD_DIR)/tests/posix_acl_test $(BUILD_DIR)/kernel/fs/posix_acl.o
	"$(BUILD_DIR)/tests/posix_acl_test"
$(BUILD_DIR)/tests/posix_acl_test: tests/posix_acl_test.cpp kernel/fs/posix_acl.cpp kernel/include/kernel/posix_acl.hpp kernel/include/kernel/credentials.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-pie -no-pie -Ikernel/include -Iinclude tests/posix_acl_test.cpp kernel/fs/posix_acl.cpp -o "$@"

.PHONY: disk-exec-images test-disk-exec test-disk-exec-uefi
disk-exec-images: check-qemu
	$(MAKE) disk disk-uefi disk-exec-programs check-gpr BUILD_DIR="$(BUILD_DIR)/disk-exec" DISK_EXEC_TEST=1 EXT2_TEST=1 AHCI_BOOT=1 AHCI_TEST=1 IOMMU_BOOT=1 IOMMU_LAB=0 IOMMU_USER_LAB=0 PCI_RESOURCES=0 BASH=0 SELF_TESTS=0 SCHED_DEBUG=0
test-disk-exec test-disk-exec-uefi: disk-exec-images
	PYTHONDONTWRITEBYTECODE=1 $(PYTHON) tools/ahci_test.py --vendor "$(IOMMU_TEST_VENDOR)" --profile exec --nic \
	  $(if $(filter 1,$(LX_WORKER_TEST)),--linux-qualifier "$(LX_QUALIFY)") \
	  $(if $(filter 1,$(LX_BENCHMARK)),--linux-benchmark --vcpu-pins "$(SERVICE_BENCH_VCPU_CPUS)" --helper-cpus "$(SERVICE_BENCH_HELPER_CPUS)") \
	  $(if $(filter %-uefi,$@),--uefi --ovmf-code "$(OVMF_CODE)" --ovmf-vars "$(OVMF_VARS)") \
	  --executables "$(BUILD_DIR)/disk-exec/userspace" \
	  --disk "$(BUILD_DIR)/disk-exec/images/tunix$(if $(filter %-uefi,$@),-uefi).img" --output "$(BUILD_DIR)/disk-exec/results"

.PHONY: test-ext2-mutation
test-ext2-mutation: test-ext2 $(BUILD_DIR)/tests/ext2_mutation_test $(BUILD_DIR)/kernel/fs/ext2_mutation.o
	@set -e; for block in 1024 2048 4096 128; do \
	  "$(BUILD_DIR)/tests/ext2_mutation_test" "$(BUILD_DIR)/tests/ext2/$$block/ext2.raw" "$(BUILD_DIR)/tests/ext2/$$block/mutated.raw"; \
	  e2fsck -fn "$(BUILD_DIR)/tests/ext2/$$block/mutated.raw"; \
	  e2fsck -fn "$(BUILD_DIR)/tests/ext2/$$block/mutated.raw.buffered"; \
	  e2fsck -fn "$(BUILD_DIR)/tests/ext2/$$block/mutated.raw.full"; \
	  $(PYTHON) tools/ext2_mutation_check.py "$(BUILD_DIR)/tests/ext2/$$block/mutated.raw"; \
	done

.PHONY: test-rtc
test: test-rtc
test-rtc: $(BUILD_DIR)/tests/rtc_test
	"$(BUILD_DIR)/tests/rtc_test"
$(BUILD_DIR)/tests/rtc_test: tests/rtc_test.cpp kernel/include/kernel/rtc.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-pie -no-pie -Ikernel/include "$<" -o "$@"

.PHONY: ext2-write-images test-ext2-write test-ext2-write-uefi test-ext4-write test-ext4-write-uefi
ext2-write-images: check-qemu
	$(MAKE) disk disk-uefi userspace privileged-programs check-gpr BUILD_DIR="$(BUILD_DIR)/ext2-write" EXT2_WRITE_TEST=1 EXT2_TEST=1 AHCI_BOOT=1 AHCI_TEST=1 IOMMU_BOOT=1 IOMMU_LAB=0 IOMMU_USER_LAB=0 PCI_RESOURCES=0 BASH=0 SELF_TESTS=0 SCHED_DEBUG=0
# Share the guest workload and the historical low-level fixture argument names.
# The normal ext4 profile uses an indexed 4 KiB volume, like the desktop.
EXT4_BLOCK_BYTES ?= $(or $(EXT2_BLOCK_BYTES),4096)
EXT4_INDEXED ?= $(or $(EXT2_INDEXED),1)
test-ext4-write test-ext4-write-uefi: EXT_WRITE_ARGS = --root-fs ext4 --ext4-data "$(or $(EXT4_DATA),ordered)" --ext2-block-bytes "$(EXT4_BLOCK_BYTES)" $(if $(filter 1,$(EXT4_INDEXED)),--ext2-indexed)
test-ext2-write test-ext2-write-uefi: EXT_WRITE_ARGS = --ext2-block-bytes "$(or $(EXT2_BLOCK_BYTES),1024)" $(if $(filter 1,$(EXT2_INDEXED)),--ext2-indexed)
test-ext2-write test-ext2-write-uefi test-ext4-write test-ext4-write-uefi: ext2-write-images
	PYTHONDONTWRITEBYTECODE=1 $(PYTHON) tools/ahci_test.py --vendor "$(IOMMU_TEST_VENDOR)" --profile ext2-write $(EXT_WRITE_ARGS) --nic \
	  $(if $(filter %-uefi,$@),--uefi --ovmf-code "$(OVMF_CODE)" --ovmf-vars "$(OVMF_VARS)") \
	  --executables "$(BUILD_DIR)/ext2-write/userspace" --disk "$(BUILD_DIR)/ext2-write/images/tunix$(if $(filter %-uefi,$@),-uefi).img" --output "$(BUILD_DIR)/ext2-write/results"

.PHONY: test-exec-policy
test: test-exec-policy
test-exec-policy: $(BUILD_DIR)/tests/exec_policy_test
	"$(BUILD_DIR)/tests/exec_policy_test"
$(BUILD_DIR)/tests/exec_policy_test: tests/exec_policy_test.cpp kernel/include/kernel/exec_policy.hpp kernel/include/kernel/credentials.hpp kernel/include/kernel/vfs_image.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-pie -no-pie -Ikernel/include -Iinclude "$<" -o "$@"

.PHONY: privileged-images test-privileged-exec test-privileged-exec-uefi
privileged-images: check-qemu
	$(MAKE) disk disk-uefi userspace privileged-programs check-gpr BUILD_DIR="$(BUILD_DIR)/privileged" PRIV_EXEC_TEST=1 EXT2_WRITE_TEST=1 EXT2_TEST=1 AHCI_BOOT=1 AHCI_TEST=1 IOMMU_BOOT=1 IOMMU_LAB=0 IOMMU_USER_LAB=0 PCI_RESOURCES=0 BASH=0 SELF_TESTS=0 SCHED_DEBUG=0
test-privileged-exec test-privileged-exec-uefi: privileged-images
	PYTHONDONTWRITEBYTECODE=1 $(PYTHON) tools/ahci_test.py --vendor "$(IOMMU_TEST_VENDOR)" --profile ext2-write --ext2-block-bytes "$(or $(EXT2_BLOCK_BYTES),1024)" $(if $(filter 1,$(EXT2_INDEXED)),--ext2-indexed) --nic \
	  $(if $(filter %-uefi,$@),--uefi --ovmf-code "$(OVMF_CODE)" --ovmf-vars "$(OVMF_VARS)") \
	  --executables "$(BUILD_DIR)/privileged/userspace" --disk "$(BUILD_DIR)/privileged/images/tunix$(if $(filter %-uefi,$@),-uefi).img" --output "$(BUILD_DIR)/privileged/results"

.PHONY: test-fat32-mutation fat32-write-images test-fat32-write test-fat32-write-uefi
test-fat32-mutation: test-fat32 $(BUILD_DIR)/tests/fat32_mutation_test $(BUILD_DIR)/kernel/fs/fat32_mutation.o
	"$(BUILD_DIR)/tests/fat32_mutation_test" "$(BUILD_DIR)/tests/fat32/fat32.raw" "$(BUILD_DIR)/tests/fat32/mutated.raw"
	fsck.fat -n "$(BUILD_DIR)/tests/fat32/mutated.raw"
$(BUILD_DIR)/tests/fat32_mutation_test: tests/fat32_mutation_test.cpp kernel/fs/fat32.cpp kernel/fs/fat32_mutation.cpp kernel/include/kernel/fat32_mutation.hpp kernel/include/kernel/fat32.hpp kernel/include/kernel/partition.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-pie -no-pie -Ikernel/include -Iinclude tests/fat32_mutation_test.cpp kernel/fs/fat32.cpp kernel/fs/fat32_mutation.cpp -o "$@"
fat32-write-images: check-qemu
	$(MAKE) disk disk-uefi check-gpr BUILD_DIR="$(BUILD_DIR)/fat32-write" FAT32_WRITE_TEST=1 FAT32_TEST=1 AHCI_BOOT=1 AHCI_TEST=1 IOMMU_BOOT=1 IOMMU_LAB=0 IOMMU_USER_LAB=0 PCI_RESOURCES=0 BASH=0 SELF_TESTS=0 SCHED_DEBUG=0
test-fat32-write test-fat32-write-uefi: fat32-write-images
	PYTHONDONTWRITEBYTECODE=1 $(PYTHON) tools/ahci_test.py --vendor "$(IOMMU_TEST_VENDOR)" --profile fat32-write --nic \
	  $(if $(filter %-uefi,$@),--uefi,) --ovmf-code "$(OVMF_CODE)" --ovmf-vars "$(OVMF_VARS)" \
	  --disk "$(BUILD_DIR)/fat32-write/images/tunix$(if $(filter %-uefi,$@),-uefi).img" --output "$(BUILD_DIR)/fat32-write/results"

.PHONY: root-test-images test-disk-root test-disk-root-uefi
root-test-images: check-qemu
	$(MAKE) disk disk-uefi root-programs check-gpr BUILD_DIR="$(BUILD_DIR)/root-test" ROOT_DISK=1 ROOT_BOOT_TEST=1 AHCI_BOOT=1 AHCI_TEST=0 IOMMU_BOOT=1 BASH=0 SELF_TESTS=0 SCHED_DEBUG=0
test-disk-root test-disk-root-uefi: root-test-images
	PYTHONDONTWRITEBYTECODE=1 $(PYTHON) tools/ahci_test.py --vendor "$(IOMMU_TEST_VENDOR)" --profile root --root-fs "$(ROOT_FS)" --nic \
	  $(if $(filter %-uefi,$@),--uefi,) --ovmf-code "$(OVMF_CODE)" --ovmf-vars "$(OVMF_VARS)" \
	  --executables "$(BUILD_DIR)/root-test/userspace" --disk "$(BUILD_DIR)/root-test/images/tunix$(if $(filter %-uefi,$@),-uefi).img" --output "$(BUILD_DIR)/root-test/results"

.PHONY: test-fat32-mutation-geometries test-root-recovery test-root-recovery-uefi
test-fat32-mutation-geometries: $(BUILD_DIR)/tests/fat32_mutation_test
	PYTHONDONTWRITEBYTECODE=1 $(PYTHON) tools/fat32_mutation_check.py "$(BUILD_DIR)/tests/fat32_mutation_test" "$(BUILD_DIR)/tests/fat32-geometries"
test-root-recovery test-root-recovery-uefi: root-test-images
	PYTHONDONTWRITEBYTECODE=1 $(PYTHON) tools/root_recovery_test.py --vendor "$(IOMMU_TEST_VENDOR)" \
	  $(if $(filter %-uefi,$@),--uefi,) --ovmf-code "$(OVMF_CODE)" --ovmf-vars "$(OVMF_VARS)" \
	  --executables "$(BUILD_DIR)/root-test/userspace" --disk "$(BUILD_DIR)/root-test/images/tunix$(if $(filter %-uefi,$@),-uefi).img" --output "$(BUILD_DIR)/root-test/recovery-$(IOMMU_TEST_VENDOR)$(if $(filter %-uefi,$@),-uefi)"

.PHONY: test-root-image-tools
test: test-root-image-tools
test-root-image-tools:
	PYTHONDONTWRITEBYTECODE=1 $(PYTHON) tests/root_image_test.py

.PHONY: root-shell-images test-root-shell test-root-shell-uefi
root-shell-images: check-qemu
	$(MAKE) disk disk-uefi root-programs check-gpr BUILD_DIR="$(BUILD_DIR)/root-shell" ROOT_DISK=1 ROOT_BOOT_TEST=1 AHCI_BOOT=1 AHCI_TEST=0 IOMMU_BOOT=1 BASH=1 SELF_TESTS=0 SCHED_DEBUG=0
test-root-shell test-root-shell-uefi: root-shell-images
	PYTHONDONTWRITEBYTECODE=1 $(PYTHON) tools/ahci_test.py --vendor "$(IOMMU_TEST_VENDOR)" --profile root --root-fs "$(ROOT_FS)" --nic --shell --one-disk \
	  $(if $(filter %-uefi,$@),--uefi,) --ovmf-code "$(OVMF_CODE)" --ovmf-vars "$(OVMF_VARS)" \
	  --executables "$(BUILD_DIR)/root-shell/userspace" --disk "$(BUILD_DIR)/root-shell/images/tunix$(if $(filter %-uefi,$@),-uefi).img" --output "$(BUILD_DIR)/root-shell/results"

.PHONY: test-terminal-discipline
test: test-terminal-discipline
test-terminal-discipline: $(BUILD_DIR)/tests/terminal_discipline_test $(BUILD_DIR)/userspace/services/terminal/discipline.o
	$(BUILD_DIR)/tests/terminal_discipline_test

$(BUILD_DIR)/tests/terminal_discipline_test: tests/terminal_discipline_test.cpp userspace/services/terminal/discipline.cpp userspace/services/terminal/discipline.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror \
	  -fsanitize=address,undefined -fno-sanitize-recover=all \
	  tests/terminal_discipline_test.cpp userspace/services/terminal/discipline.cpp -o "$@"

.PHONY: test-terminal-transactions
test: test-terminal-transactions
test-terminal-transactions: $(BUILD_DIR)/tests/terminal_transactions_test $(BUILD_DIR)/userspace/services/terminal/transactions.o
	$(BUILD_DIR)/tests/terminal_transactions_test

$(BUILD_DIR)/tests/terminal_transactions_test: tests/terminal_transactions_test.cpp userspace/services/terminal/transactions.cpp userspace/services/terminal/transactions.hpp userspace/services/terminal/discipline.cpp userspace/services/terminal/discipline.hpp userspace/services/owner_table.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror \
	  -fsanitize=address,undefined -fno-sanitize-recover=all \
	  tests/terminal_transactions_test.cpp userspace/services/terminal/transactions.cpp userspace/services/terminal/discipline.cpp -o "$@"

# Default installed shell, distinct from the disposable stage 3/4 applet suite.
.PHONY: busybox-default-images test-busybox-default test-busybox-default-uefi
busybox-default-images: check-qemu
	$(MAKE) disk disk-uefi check-gpr BUILD_DIR="$(BUILD_DIR)/busybox-default" BUSYBOX=1 BASH=0 SELF_TESTS=1

test-busybox-default test-busybox-default-uefi: busybox-default-images
	$(PYTHON) tools/keyboard_test.py --disk "$(BUILD_DIR)/busybox-default/images/tunix$(if $(filter %-uefi,$@),-uefi).img" --busybox \
	  $(if $(filter %-uefi,$@),--uefi --ovmf-code "$(OVMF_CODE)" --ovmf-vars "$(OVMF_VARS)") \
	  --cpus 2 --memory "$(QEMU_MEMORY)" --timeout 180 --require-busybox-tests --utf8-display

.PHONY: busybox-root-images test-busybox-root test-busybox-root-uefi
busybox-root-images: check-qemu
	$(MAKE) disk disk-uefi root-programs check-gpr BUILD_DIR="$(BUILD_DIR)/busybox-root" ROOT_TRANSPORT="$(ROOT_TRANSPORT)" BUSYBOX=1 BASH=0 ROOT_DISK=1 ROOT_BOOT_TEST=1 SELF_TESTS=0 SCHED_DEBUG=0

test-busybox-root test-busybox-root-uefi: busybox-root-images
	$(PYTHON) tools/ahci_test.py --vendor "$(IOMMU_TEST_VENDOR)" --profile root --root-fs "$(ROOT_FS)" --shell --shell-kind busybox --one-disk --nic \
	  $(if $(filter %-uefi,$@),--uefi --ovmf-code "$(OVMF_CODE)" --ovmf-vars "$(OVMF_VARS)") \
	  --executables "$(BUILD_DIR)/busybox-root/userspace" --disk "$(BUILD_DIR)/busybox-root/images/tunix$(if $(filter %-uefi,$@),-uefi).img" --output "$(BUILD_DIR)/busybox-root/results"

.PHONY: test-busybox-install
test: test-busybox-install
test-busybox-install:
	$(PYTHON) tests/busybox_install_test.py

.PHONY: busybox-fat32-images test-busybox-fat32 test-busybox-fat32-uefi
busybox-fat32-images: check-qemu
	$(MAKE) disk disk-uefi check-gpr BUILD_DIR="$(BUILD_DIR)/busybox-fat32" BUSYBOX=1 BASH=0 FAT32_WRITE_TEST=1 FAT32_TEST=1 AHCI_BOOT=1 AHCI_TEST=1 IOMMU_BOOT=1 SELF_TESTS=0 SCHED_DEBUG=0

test-busybox-fat32 test-busybox-fat32-uefi: busybox-fat32-images
	$(PYTHON) tools/ahci_test.py --vendor "$(IOMMU_TEST_VENDOR)" --profile fat32-write --busybox-default --nic \
	  $(if $(filter %-uefi,$@),--uefi --ovmf-code "$(OVMF_CODE)" --ovmf-vars "$(OVMF_VARS)") \
	  --disk "$(BUILD_DIR)/busybox-fat32/images/tunix$(if $(filter %-uefi,$@),-uefi).img" --output "$(BUILD_DIR)/busybox-fat32/results"

.PHONY: test-busybox-recovery
test-busybox-recovery: busybox-root-images
	$(PYTHON) tools/busybox_recovery_test.py --build-dir "$(BUILD_DIR)/busybox-root" --vendor "$(IOMMU_TEST_VENDOR)"

.PHONY: test-acpi-memory-region
test: test-acpi-memory-region
test-acpi-memory-region: $(BUILD_DIR)/tests/acpi_memory_region_test
	$<
$(BUILD_DIR)/tests/acpi_memory_region_test: tests/acpi_memory_region_test.cpp tests/hardware_heap.cpp kernel/firmware/acpi_memory_region.cpp kernel/pci/discovery.cpp kernel/include/kernel/pci.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -Ikernel/include -Ithird_party/uacpi/include \
	  -DTUNIX_ACPI_NAMESPACE=1 -fsanitize=address,undefined -fno-sanitize-recover=all \
	  tests/acpi_memory_region_test.cpp tests/hardware_heap.cpp kernel/firmware/acpi_memory_region.cpp kernel/pci/discovery.cpp -o "$@"

.PHONY: test-iommu-survey
test: test-iommu-survey
test-iommu-survey: $(BUILD_DIR)/tests/iommu_survey_test
	$<
$(BUILD_DIR)/tests/iommu_survey_test: tests/iommu_survey_test.cpp tests/hardware_heap.cpp kernel/iommu/survey.cpp kernel/drivers/display/intel_stolen.cpp kernel/include/kernel/iommu_survey.hpp kernel/include/kernel/drivers/intel_stolen.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -Ikernel/include \
	  -fsanitize=address,undefined -fno-sanitize-recover=all \
	  tests/iommu_survey_test.cpp tests/hardware_heap.cpp kernel/iommu/survey.cpp kernel/drivers/display/intel_stolen.cpp -o "$@"

.PHONY: test-controller-handoff
test: test-controller-handoff
test-controller-handoff: $(BUILD_DIR)/tests/controller_handoff_test
	$<
$(BUILD_DIR)/tests/controller_handoff_test: tests/controller_handoff_test.cpp kernel/drivers/storage/ahci_handoff.cpp kernel/drivers/storage/nvme_handoff.cpp kernel/drivers/usb/xhci_handoff.cpp kernel/drivers/timer/hpet_handoff.cpp kernel/include/kernel/drivers/handoff.hpp kernel/drivers/handoff/internal.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -Ikernel/include \
	  -fsanitize=address,undefined -fno-sanitize-recover=all \
	  tests/controller_handoff_test.cpp kernel/drivers/storage/ahci_handoff.cpp kernel/drivers/storage/nvme_handoff.cpp kernel/drivers/usb/xhci_handoff.cpp kernel/drivers/timer/hpet_handoff.cpp -o "$@"

.PHONY: test-iommu-reserved-tables
test: test-iommu-reserved-tables
test-iommu-reserved-tables: $(BUILD_DIR)/tests/iommu_reserved_tables_test
	$<
$(BUILD_DIR)/tests/iommu_reserved_tables_test: tests/iommu_reserved_tables_test.cpp tests/hardware_heap.cpp kernel/iommu/reserved_tables.cpp kernel/include/kernel/iommu_reserved_tables.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -Ikernel/include \
	  -fsanitize=address,undefined -fno-sanitize-recover=all \
	  tests/iommu_reserved_tables_test.cpp tests/hardware_heap.cpp kernel/iommu/reserved_tables.cpp -o "$@"

.PHONY: test-n100-profile
test: test-n100-profile
test-n100-profile: $(BUILD_DIR)/tests/n100_profile_test
	$<
$(BUILD_DIR)/tests/n100_profile_test: tests/n100_profile_test.cpp tests/hardware_heap.cpp kernel/firmware/pci_inventory.cpp kernel/firmware/pci_inventory.hpp kernel/include/kernel/dmar_handoff.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -Ikernel/include \
	  -fsanitize=address,undefined -fno-sanitize-recover=all \
	  tests/n100_profile_test.cpp tests/hardware_heap.cpp kernel/firmware/pci_inventory.cpp -o "$@"

.PHONY: test-usb-descriptors
test: test-usb-descriptors
test-usb-descriptors: $(BUILD_DIR)/tests/usb_descriptor_test
	$<
$(BUILD_DIR)/tests/usb_descriptor_test: tests/usb_descriptor_test.cpp kernel/include/kernel/usb/descriptor.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -Ikernel/include \
	  -fsanitize=address,undefined -fno-sanitize-recover=all $< -o "$@"

.PHONY: test-xhci-rings
test: test-xhci-rings
test-xhci-rings: $(BUILD_DIR)/tests/xhci_ring_test
	$<
$(BUILD_DIR)/tests/xhci_ring_test: tests/xhci_ring_test.cpp kernel/drivers/usb/xhci/ring.cpp kernel/include/kernel/usb/xhci_ring.hpp kernel/include/kernel/usb/xhci_completion.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -Ikernel/include \
	  -fsanitize=address,undefined -fno-sanitize-recover=all \
	  tests/xhci_ring_test.cpp kernel/drivers/usb/xhci/ring.cpp -o "$@"

.PHONY: test-xhci-capabilities
test: test-xhci-capabilities
test-xhci-capabilities: $(BUILD_DIR)/tests/xhci_capability_test
	$<
$(BUILD_DIR)/tests/xhci_capability_test: tests/xhci_capability_test.cpp kernel/drivers/usb/xhci/capability.cpp kernel/include/kernel/usb/xhci_capability.hpp kernel/drivers/handoff/internal.hpp kernel/include/kernel/drivers/handoff.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -Ikernel/include \
	  -fsanitize=address,undefined -fno-sanitize-recover=all \
	  tests/xhci_capability_test.cpp kernel/drivers/usb/xhci/capability.cpp -o "$@"

.PHONY: test-xhci-start
test: test-xhci-start
test-xhci-start: $(BUILD_DIR)/tests/xhci_start_test
	$<
$(BUILD_DIR)/tests/xhci_start_test: tests/xhci_start_test.cpp kernel/drivers/usb/xhci/start.cpp kernel/drivers/usb/xhci/capability.cpp kernel/include/kernel/usb/xhci_start.hpp kernel/include/kernel/usb/xhci_capability.hpp kernel/drivers/handoff/internal.hpp kernel/include/kernel/drivers/handoff.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -Ikernel/include \
	  -fsanitize=address,undefined -fno-sanitize-recover=all \
	  tests/xhci_start_test.cpp kernel/drivers/usb/xhci/start.cpp kernel/drivers/usb/xhci/capability.cpp -o "$@"

.PHONY: test-xhci-protocols
test: test-xhci-protocols
test-xhci-protocols: $(BUILD_DIR)/tests/xhci_protocol_test
	$<
$(BUILD_DIR)/tests/xhci_protocol_test: tests/xhci_protocol_test.cpp tests/hardware_heap.cpp kernel/drivers/usb/xhci/protocol.cpp kernel/include/kernel/usb/xhci_protocol.hpp kernel/include/kernel/owned_array.hpp kernel/drivers/handoff/internal.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -Ikernel/include \
	  -fsanitize=address,undefined -fno-sanitize-recover=all \
	  tests/xhci_protocol_test.cpp tests/hardware_heap.cpp kernel/drivers/usb/xhci/protocol.cpp -o "$@"

.PHONY: test-usb-xhci test-usb-xhci-uefi
test-usb-xhci test-usb-xhci-uefi: check-qemu
	$(MAKE) $(if $(filter test-usb-xhci-uefi,$@),disk-uefi,disk) check-gpr \
	  BUILD_DIR="$(BUILD_DIR)/usb-test" USB_START_TEST=1 SELF_TESTS=0 SCHED_DEBUG=0
	$(PYTHON) tools/usb_test.py --qemu "$(QEMU)" \
	  --disk "$(BUILD_DIR)/usb-test/images/$(if $(filter test-usb-xhci-uefi,$@),tunix-uefi,tunix).img" \
	  --output "$(BUILD_DIR)/usb-test/results" --vendor "$(IOMMU_TEST_VENDOR)" $(if $(filter 1,$(USB_TEST_HUB)),--hub) \
	  --cpu "$(QEMU_CPU)$(QEMU_WAIT_CPU)" \
	  $(if $(filter mwaitx,$(QEMU_WAIT_PROFILE)),--cpu-pm) \
	  $(if $(filter test-usb-xhci-uefi,$@),--uefi --ovmf-code "$(OVMF_CODE)" --ovmf-vars "$(OVMF_VARS)")

.PHONY: test-xhci-contexts
test: test-xhci-contexts
test-xhci-contexts: $(BUILD_DIR)/tests/xhci_context_test
	$<
$(BUILD_DIR)/tests/xhci_context_test: tests/xhci_context_test.cpp kernel/drivers/usb/xhci/context.cpp kernel/include/kernel/usb/xhci_context.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -Ikernel/include \
	  -fsanitize=address,undefined -fno-sanitize-recover=all \
	  tests/xhci_context_test.cpp kernel/drivers/usb/xhci/context.cpp -o "$@"

.PHONY: test-usb-configurations test-xhci-ports
test: test-usb-configurations test-xhci-ports
test-usb-configurations: $(BUILD_DIR)/tests/usb_configuration_test
	$<
$(BUILD_DIR)/tests/usb_configuration_test: tests/usb_configuration_test.cpp kernel/drivers/usb/core/configuration.cpp kernel/include/kernel/usb/configuration.hpp kernel/include/kernel/usb/descriptor.hpp kernel/include/kernel/owned_array.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -Ikernel/include \
	  -fsanitize=address,undefined -fno-sanitize-recover=all \
	  tests/usb_configuration_test.cpp kernel/drivers/usb/core/configuration.cpp -o "$@"
test-xhci-ports: $(BUILD_DIR)/tests/xhci_port_test
	$<
$(BUILD_DIR)/tests/xhci_port_test: tests/xhci_port_test.cpp kernel/drivers/usb/xhci/port.cpp kernel/include/kernel/usb/xhci_port.hpp kernel/drivers/handoff/internal.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -Ikernel/include \
	  -fsanitize=address,undefined -fno-sanitize-recover=all \
	  tests/xhci_port_test.cpp kernel/drivers/usb/xhci/port.cpp -o "$@"

.PHONY: test-usb-runtime test-usb-runtime-uefi
test-usb-runtime test-usb-runtime-uefi: check-qemu
	$(MAKE) $(if $(filter test-usb-runtime-uefi,$@),disk-uefi,disk) check-gpr \
	  BUILD_DIR="$(BUILD_DIR)/usb-runtime" USB_BOOT=1 USB_RUNTIME_TEST=1 SELF_TESTS=0 SCHED_DEBUG=0
	$(PYTHON) tools/usb_runtime_test.py --qemu "$(QEMU)" \
	  --disk "$(BUILD_DIR)/usb-runtime/images/$(if $(filter test-usb-runtime-uefi,$@),tunix-uefi,tunix).img" \
	  --output "$(BUILD_DIR)/usb-runtime/results" --vendor "$(IOMMU_TEST_VENDOR)" $(if $(filter 1,$(USB_TEST_HUB)),--hub) $(if $(filter 1,$(USB_TEST_PS2)),--ps2) \
	  --cpu "$(QEMU_CPU)$(QEMU_WAIT_CPU)" \
	  $(if $(filter mwaitx,$(QEMU_WAIT_PROFILE)),--cpu-pm) \
	  $(if $(filter test-usb-runtime-uefi,$@),--uefi --ovmf-code "$(OVMF_CODE)" --ovmf-vars "$(OVMF_VARS)")

.PHONY: test-usb-reports
test: test-usb-reports
test-usb-reports: $(BUILD_DIR)/tests/usb_reports_test
	$<
$(BUILD_DIR)/tests/usb_reports_test: tests/usb_reports_test.cpp kernel/drivers/usb/core/reports.cpp kernel/include/kernel/usb/reports.hpp include/tunix/internal/hid_limits.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -Ikernel/include -Iinclude \
	  -fsanitize=address,undefined -fno-sanitize-recover=all \
	  tests/usb_reports_test.cpp kernel/drivers/usb/core/reports.cpp -o "$@"

$(BUILD_DIR)/tests/hid_keyboard_test: tests/hid_keyboard_test.cpp userspace/services/input/hid/keyboard.cpp userspace/services/input/hid/keyboard.hpp include/tunix/internal/hid_limits.hpp include/tunix/internal/hid_geometry.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O1 -g -Wall -Wextra -Werror -Iinclude -fsanitize=address,undefined -fno-omit-frame-pointer tests/hid_keyboard_test.cpp userspace/services/input/hid/keyboard.cpp -o "$@"
.PHONY: test-hid-keyboard
test-hid-keyboard: $(BUILD_DIR)/tests/hid_keyboard_test
	"$<"
test: test-hid-keyboard

$(BUILD_DIR)/tests/usb_outputs_test: tests/usb_outputs_test.cpp kernel/drivers/usb/core/outputs.cpp kernel/include/kernel/usb/outputs.hpp kernel/include/kernel/usb/reports.hpp include/tunix/internal/hid_limits.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-omit-frame-pointer -Ikernel/include -Iinclude tests/usb_outputs_test.cpp kernel/drivers/usb/core/outputs.cpp -o "$@"
.PHONY: test-usb-outputs
test-usb-outputs: $(BUILD_DIR)/tests/usb_outputs_test
	"$<"
test: test-usb-outputs

$(BUILD_DIR)/tests/input_layout_test: tests/input_layout_test.cpp userspace/services/input/layout.cpp userspace/services/input/layout.hpp userspace/services/input/hid/keyboard.hpp include/tunix/input_ring.h
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O1 -g -Wall -Wextra -Werror -Iinclude -fsanitize=address,undefined -fno-omit-frame-pointer tests/input_layout_test.cpp userspace/services/input/layout.cpp -o "$@"
.PHONY: test-input-layout
test-input-layout: $(BUILD_DIR)/tests/input_layout_test
	"$<"
test: test-input-layout

$(BUILD_DIR)/tests/ps2_keys_test: tests/ps2_keys_test.cpp kernel/include/kernel/ps2_keys.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-omit-frame-pointer -Ikernel/include "$<" -o "$@"
.PHONY: test-ps2-keys
test-ps2-keys: $(BUILD_DIR)/tests/ps2_keys_test
	"$<"
test: test-ps2-keys

.PHONY: test-usb-keyboard test-usb-keyboard-uefi test-usb-shell test-usb-shell-uefi
test-usb-keyboard test-usb-keyboard-uefi test-usb-shell test-usb-shell-uefi: check-qemu
	$(MAKE) $(if $(findstring uefi,$@),disk-uefi,disk) check-gpr \
	  BUILD_DIR="$(BUILD_DIR)/usb-$(if $(findstring shell,$@),shell,keyboard)" USB_BOOT=1 USB_RUNTIME_TEST=0 \
	  BUSYBOX=$(if $(findstring shell,$@),1,0) BASH=0 SELF_TESTS=0 SCHED_DEBUG=0
	$(PYTHON) tools/keyboard_test.py --qemu "$(QEMU)" --usb $(if $(findstring shell,$@),--busybox) \
	  --disk "$(BUILD_DIR)/usb-$(if $(findstring shell,$@),shell,keyboard)/images/$(if $(findstring uefi,$@),tunix-uefi,tunix).img" \
	  --output "$(BUILD_DIR)/usb-input-results" --machine q35,kernel-irqchip=split,i8042=off \
	  --iommu "$(IOMMU_TEST_VENDOR)" --memory "$(QEMU_MEMORY)" --cpus 2 --timeout 120 \
	  --cpu "$(QEMU_CPU)$(QEMU_WAIT_CPU)" $(if $(filter mwaitx,$(QEMU_WAIT_PROFILE)),--cpu-pm) \
	  $(if $(findstring uefi,$@),--uefi --ovmf-code "$(OVMF_CODE)" --ovmf-vars "$(OVMF_VARS)")

POWER_MIXED ?= 0
.PHONY: test-power test-power-uefi test-power-unsupported test-power-root test-power-root-uefi
test-power test-power-uefi test-power-unsupported test-power-root test-power-root-uefi: check-qemu
	$(MAKE) $(if $(findstring uefi,$@),disk-uefi,disk) root-programs check-gpr \
	  BUILD_DIR="$(BUILD_DIR)/power$(if $(findstring unsupported,$@),-unsupported,$(if $(findstring root,$@),-root,-test))" \
	  SELF_TESTS=0 SCHED_DEBUG=0 BUSYBOX=1 BASH=0 POWER_TEST=1 ROOT_BOOT_TEST=$(if $(and $(findstring root,$@),$(or $(filter nvme,$(ROOT_TRANSPORT)),$(filter 1,$(POWER_MIXED)))),1,0) \
	  ROOT_DISK=$(if $(findstring root,$@),1,0) $(if $(filter 1,$(POWER_MIXED)),AHCI_BOOT=1 NVME_BOOT=1) \
	  $(if $(findstring unsupported,$@),ACPI_NAMESPACE=0 ACPI_RUNTIME=0 ACPI_HARDWARE=0 IOMMU_BOOT=0)
	$(PYTHON) tools/power_test.py --qemu "$(QEMU)" --root-fs "$(ROOT_FS)" --transport "$(ROOT_TRANSPORT)" $(if $(filter 1,$(POWER_MIXED)),--mixed) \
	  --disk "$(BUILD_DIR)/power$(if $(findstring unsupported,$@),-unsupported,$(if $(findstring root,$@),-root,-test))/images/tunix$(if $(findstring uefi,$@),-uefi).img" \
	  --output "$(BUILD_DIR)/power-results" --cpu "$(QEMU_CPU)$(QEMU_WAIT_CPU)" \
	  $(if $(filter mwaitx,$(QEMU_WAIT_PROFILE)),--cpu-pm) \
	  $(if $(findstring unsupported,$@),--unsupported) \
	  $(if $(findstring root,$@),--programs "$(BUILD_DIR)/power-root/userspace" $(if $(filter 1,$(LOG_DISK)),--logs)) \
	  $(if $(findstring uefi,$@),--uefi --ovmf-code "$(OVMF_CODE)" --ovmf-vars "$(OVMF_VARS)")

.PHONY: test-execution-account
test: test-execution-account
test-execution-account: $(BUILD_DIR)/tests/execution_account_test
	"$<"
$(BUILD_DIR)/tests/execution_account_test: tests/execution_account_test.cpp kernel/include/kernel/execution_account.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -Wall -Wextra -Werror -pthread -fsanitize=address,undefined -Ikernel/include "$<" -o "$@"

# Identical application CPU workloads on one guest CPU, with a two-vCPU boot.
.PHONY: benchmark-workload-fairness
benchmark-workload-fairness: check-qemu
	+$(MAKE) disk check-gpr BUILD_DIR="$(BUILD_DIR)/workload-runtime" \
	  SELF_TESTS=0 SCHED_DEBUG=0 LTO_DEFAULT=1 BUSYBOX=0 BASH=0 PROCESS_INFO_TEST=1 \
	  WORKLOAD_RUNTIME_TEST="$(if $(filter 1,$(SCHED_WORKLOAD_GROUPS)),2,1)"
	$(PYTHON) tools/smoke.py --qemu "$(QEMU)" \
	  --disk "$(BUILD_DIR)/workload-runtime/images/tunix.img" --accel "$(USER_TEST_ACCEL)" \
	  --cpu "$(USER_TEST_CPU)$(QEMU_WAIT_CPU)" --cpus 2 --memory "$(QEMU_MEMORY)" --timeout 100 \
	  $(if $(filter mwaitx,$(QEMU_WAIT_PROFILE)),--cpu-pm) \
	  --vcpu-cpus "$(SERVICE_BENCH_VCPU_CPUS)" --helper-cpus "$(SERVICE_BENCH_HELPER_CPUS)" \
	  --affinity-report "$(BUILD_DIR)/workload-runtime/affinity.json" \
	  --pin-checkpoint 'userspace: scoped workload groups, CPU samples and fork/exec passed' \
	  --pin-measurement-start 'P7LIVE ' \
	  --expect 'keytest: ready>' --require 'P7LIVE workload runtime passed'

.PHONY: test-process-info test-process-info-uefi
test-process-info test-process-info-uefi: check-qemu
	$(MAKE) $(if $(filter test-process-info-uefi,$@),disk-uefi,disk) check-gpr BUILD_DIR="$(BUILD_DIR)/process-info" SELF_TESTS=0 SCHED_DEBUG=0 PERF_TESTS=0 BASH=0 PROCESS_INFO_TEST=1
	$(PYTHON) tools/smoke.py --qemu "$(QEMU)" --disk "$(BUILD_DIR)/process-info/images/tunix$(if $(filter test-process-info-uefi,$@),-uefi).img" \
	  $(if $(filter test-process-info-uefi,$@),--uefi --ovmf-code "$(OVMF_CODE)" --ovmf-vars "$(OVMF_VARS)") \
	  --accel kvm --cpu "$(QEMU_CPU)$(QEMU_WAIT_CPU)" --cpus 2 --memory "$(QEMU_MEMORY)" --timeout 90 \
	  $(if $(filter mwaitx,$(QEMU_WAIT_PROFILE)),--cpu-pm) \
	  --expect 'keytest: ready>' --require 'userspace: process observation and production accounting passed' \
	  --require 'userspace: scoped workload groups, CPU samples and fork/exec passed'

# Oversubscribed guests exercise membership across bit 63. This is a
# functional check; elapsed time depends heavily on host scheduling.
.PHONY: test-wide-smp
test-wide-smp: check-qemu
	$(MAKE) disk check-gpr BUILD_DIR="$(BUILD_DIR)/process-info" SELF_TESTS=0 SCHED_DEBUG=0 PERF_TESTS=0 BASH=0 PROCESS_INFO_TEST=1
	$(PYTHON) tools/smoke.py --qemu "$(QEMU)" --disk "$(BUILD_DIR)/process-info/images/tunix.img" \
	  --accel kvm --cpu "$(QEMU_CPU)$(QEMU_WAIT_CPU)" --cpus 65 --memory "$(QEMU_MEMORY)" --timeout 240 \
	  $(if $(filter mwaitx,$(QEMU_WAIT_PROFILE)),--cpu-pm) --expect 'userspace: execution on CPU 64 verified'

.PHONY: test-terminal-screen test-top test-top-uefi
test: test-terminal-screen
test-terminal-screen: $(BUILD_DIR)/tests/terminal_screen_test
	"$<"
$(BUILD_DIR)/tests/terminal_screen_test: tests/terminal_screen_test.cpp userspace/programs/compositor/tvvt_compose.hpp userspace/programs/compositor/tvvt_latin_composition.inc userspace/programs/compositor/tvvt_history.hpp userspace/services/terminal/screen.hpp userspace/services/terminal/cursor.hpp include/tunix/terminal_cursor.h include/tunix/terminal_cell.h userspace/libc/unicode_properties.hpp userspace/libc/unicode_ctype_data.inc
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -Wall -Wextra -Werror -fsanitize=address,undefined -Iinclude "$<" -o "$@"
test-top test-top-uefi: busybox-default-images
	$(PYTHON) tools/keyboard_test.py --qemu "$(QEMU)" --disk "$(BUILD_DIR)/busybox-default/images/tunix$(if $(filter test-top-uefi,$@),-uefi).img" --busybox --top --memory "$(QEMU_MEMORY)" --timeout 180 --cpus 2 --cpu "$(USER_TEST_CPU)" $(if $(filter 1,$(USER_TEST_CPU_PM)),--cpu-pm) \
	  $(if $(filter test-top-uefi,$@),--uefi --ovmf-code "$(OVMF_CODE)" --ovmf-vars "$(OVMF_VARS)")

.PHONY: test-libc-usage
test: test-libc-usage
test-libc-usage: $(BUILD_DIR)/tests/libc_usage_test
	"$<"
$(BUILD_DIR)/tests/libc_usage.o: userspace/libc/usage.cpp include/tunix/usage.h include/tunix/cpu_clock.h include/tunix/abi.h include/tunix/resource.h include/tunix/scheduling.h \
  userspace/include/sys/resource.h userspace/include/sys/time.h userspace/include/sys/times.h \
  userspace/include/time.h userspace/include/unistd.h userspace/include/tunix.h
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -ffreestanding -O2 -Wall -Wextra -Werror -fsanitize=address,undefined \
	  -nostdinc -isystem "$(shell $(HOST_CXX) -print-file-name=include)" -Iuserspace/include -Iinclude \
	  -Dgetrusage=tested_getrusage -Dtimes=tested_times -Dclock=tested_clock \
	  -Dclock_getcpuclockid=tested_clock_getcpuclockid \
	  -Dsysconf=tested_sysconf -Dclock_gettime=tested_clock_gettime -c "$<" -o "$@"
$(BUILD_DIR)/tests/libc_usage_test: tests/libc_usage_test.cpp $(BUILD_DIR)/tests/libc_usage.o
	$(HOST_CXX) -std=c++20 -O2 -Wall -Wextra -Werror -fsanitize=address,undefined -Iinclude $^ -o "$@"

.PHONY: test-clock-references
test: test-clock-references
test-clock-references: $(BUILD_DIR)/tests/clock_references_test
	"$<"
$(BUILD_DIR)/tests/clock_references_test: tests/clock_references_test.cpp tests/hardware_heap.cpp kernel/include/kernel/clock_references.hpp include/tunix/cpu_clock.h include/tunix/internal/object_index.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -Wall -Wextra -Werror -fsanitize=address,undefined -Ikernel/include -Iinclude "$<" tests/hardware_heap.cpp -o "$@"

.PHONY: test-ps
test: test-ps
test-ps: $(BUILD_DIR)/tests/ps_test
	"$<"
$(BUILD_DIR)/tests/ps_test: tests/ps_test.cpp userspace/tools/ps.cpp include/tunix/process_info.h
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -Wall -Wextra -Werror -fsanitize=address,undefined -Iinclude "$<" -o "$@"

.PHONY: test-hardware-commands
test: test-hardware-commands
test-hardware-commands: $(BUILD_DIR)/tests/hardware_command_test
	$(PYTHON) tests/hardware_command_test.py "$<"
$(BUILD_DIR)/tests/hardware_command_test: tests/hardware_command_test.cpp userspace/tools/hardware.cpp userspace/tools/pci.cpp include/tunix/hardware_info.h
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -Wall -Wextra -Werror -fsanitize=address,undefined -Iinclude "$<" userspace/tools/pci.cpp -o "$@"

.PHONY: test-usb-inventory
test: test-usb-inventory
test-usb-inventory: $(BUILD_DIR)/tests/usb_inventory_test
	"$<"
$(BUILD_DIR)/tests/usb_inventory_test: tests/usb_inventory_test.cpp kernel/include/kernel/usb/inventory.hpp include/tunix/hardware_info.h
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -Wall -Wextra -Werror -fsanitize=address,undefined -Iinclude -Ikernel/include "$<" -o "$@"

.PHONY: test-block-observation
test: test-block-observation
test-block-observation: $(BUILD_DIR)/tests/block_observation_test
	"$<"
$(BUILD_DIR)/tests/block_observation_test: tests/block_observation_test.cpp tests/hardware_heap.cpp kernel/include/kernel/block_observation.hpp include/tunix/hardware_info.h
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -Wall -Wextra -Werror -fsanitize=address,undefined -Iinclude -Ikernel/include "$<" tests/hardware_heap.cpp -o "$@"

.PHONY: test-log-ring
test: test-log-ring
test-log-ring: $(BUILD_DIR)/tests/log_ring_test
	"$<"
$(BUILD_DIR)/tests/log_ring_test: tests/log_ring_test.cpp kernel/include/kernel/log_ring.hpp kernel/include/kernel/format.hpp include/tunix/kernel_log.h
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -Wall -Wextra -Werror -pthread -fsanitize=address,undefined -Iinclude -Ikernel/include "$<" -o "$@"

.PHONY: test-kernel-log test-kernel-log-uefi
test-kernel-log test-kernel-log-uefi:
	$(MAKE) $(if $(filter test-kernel-log-uefi,$@),test-process-info-uefi,test-process-info) LOG_TEST=1

.PHONY: test-kernel-log-command
test: test-kernel-log-command
test-kernel-log-command: $(BUILD_DIR)/tests/kernel_log_command_test
	"$<"
$(BUILD_DIR)/tests/kernel_log_command_test: tests/kernel_log_command_test.cpp userspace/tools/kernel_log.cpp include/tunix/kernel_log.h include/tunix/log_style.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -Wall -Wextra -Werror -fsanitize=address,undefined -Iinclude "$<" -o "$@"

.PHONY: test-less test-less-uefi
test-less test-less-uefi: busybox-default-images
	$(PYTHON) tools/keyboard_test.py --qemu "$(QEMU)" --disk "$(BUILD_DIR)/busybox-default/images/tunix$(if $(filter test-less-uefi,$@),-uefi).img" --busybox --less --require-busybox-tests --memory "$(QEMU_MEMORY)" --timeout 180 --cpus 2 --cpu "$(USER_TEST_CPU)" $(if $(filter 1,$(USER_TEST_CPU_PM)),--cpu-pm) \
	  $(if $(filter test-less-uefi,$@),--uefi --ovmf-code "$(OVMF_CODE)" --ovmf-vars "$(OVMF_VARS)")

.PHONY: test-loader-registry
test: test-loader-registry
test-loader-registry: $(BUILD_DIR)/tests/loader_registry_test
	"$<"
$(BUILD_DIR)/tests/loader_registry_test: tests/loader_registry_test.cpp include/tunix/loader_object.hpp userspace/ldso/version.hpp userspace/ldso/symbol_index.hpp userspace/ldso/registry.hpp userspace/ldso/vector.hpp userspace/ldso/callbacks.hpp include/tunix/internal/object_index.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -Wall -Wextra -Werror -fsanitize=address,undefined -Iinclude "$<" -o "$@"

.PHONY: test-compat-observe
test: test-compat-observe
test-compat-observe: $(BUILD_DIR)/tests/compat_observe_test
	"$<"
$(BUILD_DIR)/tests/compat_observe_test: tests/compat_observe_test.cpp userspace/compat/observe.cpp userspace/compat/include/sys/sysctl.h userspace/compat/include/sys/sysinfo.h include/tunix/hardware_info.h include/tunix/checked_copy.h
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -Wall -Wextra -Werror -fsanitize=address,undefined -Iuserspace/compat/include -Iinclude $(filter %.cpp,$^) -o "$@"

.PHONY: test-vfs-topology
test: test-vfs-topology
test-vfs-topology: $(BUILD_DIR)/tests/vfs_topology_test $(BUILD_DIR)/kernel/fs/topology.o
	$(BUILD_DIR)/tests/vfs_topology_test
$(BUILD_DIR)/tests/vfs_topology_test: tests/vfs_topology_test.cpp kernel/fs/topology.cpp kernel/fs/path.cpp kernel/include/kernel/vfs_topology.hpp kernel/include/kernel/vfs_nodes.hpp kernel/include/kernel/vfs_path.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-pie -no-pie -Ikernel/include -Iinclude tests/vfs_topology_test.cpp kernel/fs/topology.cpp kernel/fs/path.cpp -o "$@"

.PHONY: test-mount-propagation
test: test-mount-propagation
test-mount-propagation: $(BUILD_DIR)/tests/mount_propagation_test $(BUILD_DIR)/kernel/fs/mount_propagation.o
	"$<"
$(BUILD_DIR)/tests/mount_propagation_test: tests/mount_propagation_test.cpp kernel/fs/mount_propagation.cpp kernel/include/kernel/mount_propagation.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-pie -no-pie -Ikernel/include -Iinclude tests/mount_propagation_test.cpp kernel/fs/mount_propagation.cpp -o "$@"

.PHONY: test-compatibility-service test-compatibility-service-uefi
test-compatibility-service test-compatibility-service-uefi: check-qemu
	$(MAKE) disk$(if $(filter %-uefi,$@),-uefi,) check-gpr BUILD_DIR="$(BUILD_DIR)/compatibility-test" COMPAT_TEST=1 SELF_TESTS=0 SCHED_DEBUG=0 BUSYBOX=1
	$(PYTHON) tools/smoke.py --disk "$(BUILD_DIR)/compatibility-test/images/tunix$(if $(filter %-uefi,$@),-uefi).img" \
	  --accel "$(USER_TEST_ACCEL)" --cpu "$(USER_TEST_CPU)" --cpus 2 --memory "$(QEMU_MEMORY)" --timeout 90 \
	  $(if $(filter 1,$(USER_TEST_CPU_PM)),--cpu-pm) \
	  $(if $(filter %-uefi,$@),--uefi --ovmf-code "$(OVMF_CODE)" --ovmf-vars "$(OVMF_VARS)",) \
	  --expect 'userspace: signed compatibility views, scoped authority, sysctl and restart passed' \
	  --require 'userspace: signed compatibility views, scoped authority, sysctl and restart passed' \
	  --expect-any 'compat-srv: FAILED'

.PHONY: test-compatibility-root test-compatibility-root-uefi
test-compatibility-root test-compatibility-root-uefi: check-qemu
	$(MAKE) disk disk-uefi root-programs check-gpr BUILD_DIR="$(BUILD_DIR)/compatibility-root" COMPAT_TEST=1 ROOT_DISK=1 ROOT_BOOT_TEST=1 SELF_TESTS=0 SCHED_DEBUG=0 BUSYBOX=1 BASH=0
	$(PYTHON) tools/ahci_test.py --vendor "$(IOMMU_TEST_VENDOR)" --profile root --nic --shell --shell-kind busybox --one-disk --compatibility \
	  $(if $(filter %-uefi,$@),--uefi,) --ovmf-code "$(OVMF_CODE)" --ovmf-vars "$(OVMF_VARS)" \
	  --executables "$(BUILD_DIR)/compatibility-root/userspace" --disk "$(BUILD_DIR)/compatibility-root/images/tunix$(if $(filter %-uefi,$@),-uefi).img" --output "$(BUILD_DIR)/compatibility-root/results"

.PHONY: test-service-dispatch
test: test-service-dispatch
test-service-dispatch: $(BUILD_DIR)/tests/service_dispatch_test
	$<
$(BUILD_DIR)/tests/service_dispatch_test: tests/service_dispatch_test.cpp userspace/libc/service_dispatch.hpp include/tunix/abi.h
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-pie -no-pie -Iinclude "$<" -o "$@"

.PHONY: test-service-stream test-service-stream-uefi test-service-stream-buffer
test: test-service-stream-buffer
$(BUILD_DIR)/tests/service_stream_test: tests/service_stream_test.cpp userspace/services/stream/buffer.hpp include/tunix/stream_service.h
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -g -O1 -fsanitize=address,undefined -fno-omit-frame-pointer -no-pie -Wall -Wextra -Werror -Iinclude "$<" -o "$@"
test-service-stream-buffer: $(BUILD_DIR)/tests/service_stream_test
	"$<"

test-service-stream test-service-stream-uefi: check-qemu
	$(MAKE) $(if $(findstring uefi,$@),disk-uefi,disk) check-gpr BUILD_DIR="$(BUILD_DIR)/service-stream" \
	  STREAM_TEST=1 SELF_TESTS=0 SCHED_DEBUG=0 BUSYBOX=0 BASH=0
	$(PYTHON) tools/smoke.py --qemu "$(QEMU)" \
	  --disk "$(BUILD_DIR)/service-stream/images/$(if $(findstring uefi,$@),tunix-uefi,tunix).img" \
	  --cpu "$(QEMU_CPU)$(QEMU_WAIT_CPU)" $(if $(filter mwaitx,$(QEMU_WAIT_PROFILE)),--cpu-pm) \
	  --cpus 2 --memory "$(QEMU_MEMORY)" --timeout 120 --expect 'userspace: service stream dispatch/authority/lifetime passed' \
	  --require 'stream-srv: uncertain detach inert reservations passed' \
	  --expect-any 'service-stream: FAILED' --require 'userspace: service stream dispatch/authority/lifetime passed' \
	  $(if $(findstring uefi,$@),--uefi --ovmf-code "$(OVMF_CODE)" --ovmf-vars "$(OVMF_VARS)")

# Production VM paths with only the focused shared-memory userspace suite enabled.
SHARED_RESIZE_CPUS ?= 4
.PHONY: test-shared-resize test-shared-resize-uefi
test-shared-resize test-shared-resize-uefi: check-qemu
	$(MAKE) $(if $(filter test-shared-resize-uefi,$@),disk-uefi,disk) check-gpr BUILD_DIR="$(BUILD_DIR)/shared-resize-test" BASH=0 SELF_TESTS=0 SCHED_DEBUG=0 PERF_TESTS=0 SHARED_RESIZE_TEST=1
	$(PYTHON) tools/smoke.py --qemu "$(QEMU)" --disk "$(BUILD_DIR)/shared-resize-test/images/tunix$(if $(filter test-shared-resize-uefi,$@),-uefi).img" \
	  --accel "$(USER_TEST_ACCEL)" --cpu "$(USER_TEST_CPU)" --cpus "$(SHARED_RESIZE_CPUS)" --memory "$(QEMU_MEMORY)" --timeout 120 \
	  $(if $(filter test-shared-resize-uefi,$@),--uefi --ovmf-code "$(OVMF_CODE)" --ovmf-vars "$(OVMF_VARS)") \
	  $(if $(filter 1,$(USER_TEST_CPU_PM)),--cpu-pm) --expect 'keytest: ready>' \
	  --require 'userspace: live shared resize EOF/aliases/futex/events passed' \
	  --require 'userspace: POSIX named memory/semaphores passed'

SHARED_RESIZE_BENCH_MODE ?= 3
SHARED_RESIZE_BENCH_VCPU_CPUS ?= 1,2
SHARED_RESIZE_BENCH_HELPER_CPUS ?= 0,8,16,24
.PHONY: benchmark-shared-resize
benchmark-shared-resize: check-qemu
	$(MAKE) disk check-gpr BUILD_DIR="$(BUILD_DIR)/shared-resize-benchmark" BASH=0 SELF_TESTS=0 SCHED_DEBUG=0 PERF_TESTS=0 LTO_DEFAULT=1 SHARED_RESIZE_TEST=$(SHARED_RESIZE_BENCH_MODE)
	$(PYTHON) tools/smoke.py --qemu "$(QEMU)" --disk "$(BUILD_DIR)/shared-resize-benchmark/images/tunix.img" \
	  --accel kvm --cpu "$(USER_TEST_CPU)" --cpus 2 --memory "$(QEMU_MEMORY)" --timeout 120 --native-wait \
	  --vcpu-cpus "$(SHARED_RESIZE_BENCH_VCPU_CPUS)" --helper-cpus "$(SHARED_RESIZE_BENCH_HELPER_CPUS)" \
	  --affinity-report "$(BUILD_DIR)/shared-resize-benchmark/affinity.json" \
	  --pin-checkpoint 'shared-resize-bench: ready' --pin-measurement-start 'shared-resize-bench: sample=' \
	  --require 'clock: common source=validated-TSC' --expect 'shared-resize-bench: passed'

.PHONY: test-nvme-protocol
test: test-nvme-protocol
test-nvme-protocol: $(BUILD_DIR)/tests/nvme_protocol_test $(BUILD_DIR)/kernel/drivers/storage/nvme/protocol.o
	$(BUILD_DIR)/tests/nvme_protocol_test

$(BUILD_DIR)/tests/nvme_protocol_test: tests/nvme_protocol_test.cpp tests/hardware_heap.cpp kernel/drivers/storage/nvme/protocol.cpp kernel/block/request.cpp kernel/include/kernel/nvme_protocol.hpp kernel/include/kernel/block.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-pie -no-pie -Ikernel/include tests/nvme_protocol_test.cpp tests/hardware_heap.cpp kernel/drivers/storage/nvme/protocol.cpp kernel/block/request.cpp -o "$@"

.PHONY: nvme-images test-nvme test-nvme-uefi
nvme-images: check-qemu
	$(MAKE) disk disk-uefi check-gpr BUILD_DIR="$(BUILD_DIR)/nvme" NVME_BOOT=1 NVME_TEST=1 AHCI_BOOT=0 AHCI_TEST=0 IOMMU_BOOT=1 IOMMU_LAB=0 IOMMU_USER_LAB=0 PCI_RESOURCES=0 BASH=0 BUSYBOX=0 SELF_TESTS=0 SCHED_DEBUG=0

NVME_TEST_PROFILE ?= normal
NVME_TEST_CONTROLLERS ?= 1
NVME_TEST_CPUS ?= 2
NVME_TEST_QUEUES ?= 4
NVME_TEST_NAMESPACES ?= 2
test-nvme test-nvme-uefi: nvme-images
	PYTHONDONTWRITEBYTECODE=1 $(PYTHON) tools/nvme_test.py --intel-aw-bits "$(IOMMU_TEST_INTEL_AW_BITS)" --vendor "$(IOMMU_TEST_VENDOR)" --profile "$(NVME_TEST_PROFILE)" --controllers "$(NVME_TEST_CONTROLLERS)" --cpus "$(NVME_TEST_CPUS)" --queues "$(NVME_TEST_QUEUES)" --namespaces "$(NVME_TEST_NAMESPACES)" \
	  $(if $(filter %-uefi,$@),--uefi --ovmf-code "$(OVMF_CODE)" --ovmf-vars "$(OVMF_VARS)") \
	  --disk "$(BUILD_DIR)/nvme/images/tunix$(if $(filter %-uefi,$@),-uefi).img" --output "$(BUILD_DIR)/nvme/results"

.PHONY: test-ahci-multi test-ahci-multi-uefi test-ahci-multi-error
test-ahci-multi test-ahci-multi-uefi test-ahci-multi-error: ahci-images
	$(PYTHON) tools/ahci_test.py --multi-controller $(if $(filter %-error,$@),--profile io-error) --vendor "$(IOMMU_TEST_VENDOR)" \
	  $(if $(filter %-uefi,$@),--uefi --ovmf-code "$(OVMF_CODE)" --ovmf-vars "$(OVMF_VARS)") \
	  --disk "$(BUILD_DIR)/ahci/images/tunix$(if $(filter %-uefi,$@),-uefi).img" --output "$(BUILD_DIR)/ahci/results"

# Reuse filesystem policy/persistence fixtures with a different block transport.
.PHONY: test-nvme-fat32 test-nvme-fat32-uefi test-nvme-ext2 test-nvme-ext2-uefi
test-nvme-fat32 test-nvme-fat32-uefi test-nvme-ext2 test-nvme-ext2-uefi: check-qemu
	$(MAKE) disk disk-uefi userspace privileged-programs check-gpr \
	  BUILD_DIR="$(BUILD_DIR)/nvme-$(if $(findstring fat32,$@),fat32,ext2)" \
	  $(if $(findstring fat32,$@),FAT32_TEST=1 FAT32_WRITE_TEST=1,EXT2_TEST=1 EXT2_WRITE_TEST=1) \
	  NVME_BOOT=1 NVME_TEST=0 AHCI_BOOT=0 AHCI_TEST=0 IOMMU_BOOT=1 \
	  BUSYBOX=0 BASH=0 SELF_TESTS=0 SCHED_DEBUG=0
	$(PYTHON) tools/ahci_test.py --transport nvme --vendor "$(IOMMU_TEST_VENDOR)" --nic \
	  --profile $(if $(findstring fat32,$@),fat32-write,ext2-write) $(if $(findstring ext2,$@),--ext2-block-bytes "$(or $(EXT2_BLOCK_BYTES),1024)") $(if $(and $(filter 1,$(EXT2_INDEXED)),$(findstring ext2,$@)),--ext2-indexed) \
	  $(if $(filter %-uefi,$@),--uefi --ovmf-code "$(OVMF_CODE)" --ovmf-vars "$(OVMF_VARS)") \
	  --executables "$(BUILD_DIR)/nvme-$(if $(findstring fat32,$@),fat32,ext2)/userspace" \
	  --disk "$(BUILD_DIR)/nvme-$(if $(findstring fat32,$@),fat32,ext2)/images/tunix$(if $(filter %-uefi,$@),-uefi).img" \
	  --output "$(BUILD_DIR)/nvme-$(if $(findstring fat32,$@),fat32,ext2)/results"

.PHONY: test-nvme-read-uefi
test-nvme-read-uefi: nvme-hardware-uefi check-qemu
	$(PYTHON) tools/nvme_test.py --profile filesystems-read --namespaces 3 --vendor "$(IOMMU_TEST_VENDOR)" \
	  --uefi --ovmf-code "$(OVMF_CODE)" --ovmf-vars "$(OVMF_VARS)" \
	  --disk "$(NVME_HARDWARE_BUILD_DIR)/images/tunix-uefi.img" --output "$(BUILD_DIR)/nvme/read-probe"

.PHONY: test-ext2-index

test-ext2-index: $(BUILD_DIR)/tests/ext2_index_test
	$(PYTHON) tools/ext2_index_fixture.py "$(BUILD_DIR)/tests/ext2-index-matrix" --test "$<"

.PHONY: test-ext2-hash
test-ext2-hash: $(BUILD_DIR)/tests/ext2_hash_test
	$(PYTHON) tools/ext2_hash_test.py "$<"
$(BUILD_DIR)/tests/ext2_hash_test: tests/ext2_hash_test.cpp kernel/fs/ext2_hash.cpp kernel/fs/ext2_htree.cpp kernel/include/kernel/ext2_htree.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-pie -no-pie -Ikernel/include -Iinclude $(filter %.cpp,$^) -o "$@"
test-ext2-index: test-ext2-hash

.PHONY: test-nvme-write-window
test: test-nvme-write-window
test-nvme-write-window: $(BUILD_DIR)/tests/nvme_write_window_test
	$<
$(BUILD_DIR)/tests/nvme_write_window_test: tests/nvme_write_window_test.cpp kernel/include/kernel/nvme_write_window.hpp kernel/include/kernel/block.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-pie -no-pie -Ikernel/include $< -o "$@"

.PHONY: test-nvme-persist-uefi test-nvme-installed-uefi
test-nvme-persist-uefi: nvme-persist-uefi
test-nvme-installed-uefi: n100-root-uefi
test-nvme-persist-uefi test-nvme-installed-uefi: check-qemu test-nvme-write-window
	@set -eu; base="$(if $(findstring installed,$@),$(N100_ROOT_BUILD_DIR),$(NVME_PERSIST_BUILD_DIR))"; \
	for fs in ext2 ext4; do \
	  set -- $(if $(findstring installed,$@),--root) --disk "$$base/images/tunix-uefi.img" \
	    --filesystem "$$fs" --partuuid "$(NVME_PERSIST_PARTUUID)" --fsuuid "$(NVME_PERSIST_FSUUID)" \
	    --vendor "$(IOMMU_TEST_VENDOR)" --uefi --ovmf-code "$(OVMF_CODE)" --ovmf-vars "$(OVMF_VARS)"; \
	  results="$$base/vm-$(IOMMU_TEST_VENDOR)-$$fs"; \
	  $(PYTHON) tools/nvme_persist_test.py "$$@" --output "$$results"; \
	  $(PYTHON) tools/nvme_persist_test.py "$$@" --refuse --output "$$results-refused"; \
	  if [ "$(findstring installed,$@)" = installed ] && [ "$$fs" = ext4 ]; then \
	    $(PYTHON) tools/nvme_persist_test.py "$$@" --interrupt --output "$$results-crash"; \
	  fi; \
	done

.PHONY: test-loader-protection
test: test-loader-protection
test-loader-protection: $(BUILD_DIR)/tests/loader_protection_test
	"$<"
$(BUILD_DIR)/tests/loader_protection_test: tests/loader_protection_test.cpp userspace/ldso/protection.hpp include/tunix/loader_object.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O1 -g -Wall -Wextra -Werror -Iinclude "$<" -o "$@"

.PHONY: test-loader-ifunc
test: test-loader-ifunc
test-loader-ifunc: $(BUILD_DIR)/tests/loader_ifunc_test
	"$<"
$(BUILD_DIR)/tests/loader_ifunc_test: tests/loader_ifunc_test.cpp userspace/ldso/ifunc.hpp userspace/ldso/relocation.hpp include/tunix/loader_object.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-pie -no-pie -Iinclude "$<" -o "$@"

.PHONY: test-libc-memory
test: test-libc-memory
test-libc-memory: $(BUILD_DIR)/tests/libc_memory_test
	$<
$(BUILD_DIR)/tests/libc_memory_test: tests/libc_memory_test.cpp userspace/libc/memory.cpp include/tunix/cpu_features.h
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Iinclude -Wall -Wextra -Wno-unused-function -fsanitize=address,undefined -fno-pie -no-pie "$<" -o "$@"

.PHONY: benchmark-libc-memory-host
# Explicit host microbenchmark; this is not guest/service latency qualification.
LIBC_BENCH_CPU ?= 1
benchmark-libc-memory-host: $(BUILD_DIR)/tests/libc_memory_benchmark
	taskset -c "$(LIBC_BENCH_CPU)" $<
$(BUILD_DIR)/tests/libc_memory_benchmark: tests/libc_memory_benchmark.cpp userspace/libc/memory.cpp include/tunix/cpu_features.h
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -Iinclude -fno-tree-vectorize -fno-tree-loop-distribute-patterns "$<" -o "$@"

.PHONY: test-fortuna
test: test-fortuna
test-fortuna: $(BUILD_DIR)/tests/fortuna_test $(BUILD_DIR)/tests/fortuna_sha_ni_test
	$<
	$(BUILD_DIR)/tests/fortuna_sha_ni_test
$(BUILD_DIR)/tests/fortuna_sha_ni_test: private SHA_TEST_FLAGS = -DTUNIX_SHA256_USER
$(BUILD_DIR)/tests/fortuna_sha_ni_test: kernel/arch/x86_64/sha256_ni.S
$(BUILD_DIR)/tests/fortuna_test $(BUILD_DIR)/tests/fortuna_sha_ni_test: tests/fortuna_test.cpp \
  kernel/crypto/fortuna.cpp kernel/crypto/sha256.cpp kernel/crypto/chacha.cpp \
  kernel/crypto/chacha_simd.cpp kernel/crypto/chacha_core.hpp \
  kernel/include/kernel/fortuna.hpp include/tunix/crypto/sha256.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -Ikernel/include $(SHA_TEST_FLAGS) \
	  -fsanitize=address,undefined -fno-pie -no-pie $(filter %.cpp %.S,$^) -lcrypto -o "$@"

.PHONY: benchmark-sha256
benchmark-sha256: check-qemu
	$(MAKE) disk check-gpr BUILD_DIR="$(BUILD_DIR)/sha256-benchmark" BASH=0 BUSYBOX=0 \
	  SELF_TESTS=0 SCHED_DEBUG=0 PERF_TESTS=1 SHA256_BENCHMARK=1 LTO_DEFAULT=1
	$(PYTHON) tools/smoke.py --qemu "$(QEMU)" --disk "$(BUILD_DIR)/sha256-benchmark/images/tunix.img" \
	  --accel kvm --cpu host,migratable=off --machine q35,kernel-irqchip=split --iommu "$(QEMU_IOMMU_PROFILE)" \
	  --native-wait "$(QEMU_WAIT_PROFILE)" --cpus 2 --memory "$(QEMU_MEMORY)" --timeout 60 \
	  --vcpu-cpus "$(SERVICE_BENCH_VCPU_CPUS)" --helper-cpus "$(SERVICE_BENCH_HELPER_CPUS)" \
	  --affinity-report "$(BUILD_DIR)/sha256-benchmark/affinity.json" \
	  --pin-checkpoint 'sha256: placement checkpoint' --pin-measurement-start 'sha256: measurement start' \
	  --expect 'init: native wait backend=' --require 'clock: common source=validated-TSC' \
	  --require 'sha256: benchmark complete'

# Exercise the placement axes independently. Require successful randomization
# for enabled axes in a roomy guest with the native CPU and complete RAM map.
.PHONY: test-kaslr test-kaslr-uefi
test-kaslr test-kaslr-uefi: check-qemu
	@set -e; for virtual in 1 0; do for physical in 1 0; do \
	  dir="$(BUILD_DIR)/kaslr-$$virtual-$$physical"; \
	  $(MAKE) $(if $(filter test-kaslr-uefi,$@),disk-uefi,disk) check-gpr BUILD_DIR="$$dir" \
	    KASLR=$$virtual KASLR_PHYSICAL=$$physical BASH=0 BUSYBOX=0; \
	  v=debug; p=loader; \
	  if test "$$virtual" = 1; then v=randomized; fi; \
	  if test "$$physical" = 1; then p=randomized; fi; \
	  $(PYTHON) tools/smoke.py --qemu "$(QEMU)" --disk "$$dir/images/tunix$(if $(filter test-kaslr-uefi,$@),-uefi).img" \
	    --cpus "$(KVM_TEST_CPUS)" --cpu "$(KVM_TEST_CPU)" --timeout 90 \
	    $(if $(filter test-kaslr-uefi,$@),--uefi --ovmf-code "$(OVMF_CODE)" --ovmf-vars "$(OVMF_VARS)") \
	    --require "kernel placement virtual=$$v physical=$$p"; \
	done; done

# Exercise the same missing CPU entropy sources both before init and in
# the explicit diagnostic image. Only the latter permits unseeded user code.
.PHONY: test-aslr-unseeded test-random-unseeded
test-aslr-unseeded: private SEED_POLICY = USER_ASLR=1 RANDOM_UNSEEDED_TEST=0
test-aslr-unseeded: private SEED_RESULT = [panic] random: no trusted seed for userspace ASLR
test-random-unseeded: private SEED_POLICY = USER_ASLR=0 RANDOM_UNSEEDED_TEST=1
test-random-unseeded: private SEED_RESULT = userspace: unseeded random refusal, poll, write and signal tests passed
test-aslr-unseeded test-random-unseeded: check-qemu
	$(MAKE) disk check-gpr BUILD_DIR="$(BUILD_DIR)/$(@:test-%=%)" \
	  SELF_TESTS=0 SCHED_DEBUG=0 BUSYBOX=0 BASH=0 KASLR=1 KASLR_PHYSICAL=1 \
	  $(SEED_POLICY)
	$(PYTHON) tools/smoke.py --qemu "$(QEMU)" --disk "$(BUILD_DIR)/$(@:test-%=%)/images/tunix.img" \
	  --cpu 'host,migratable=off,-rdseed,-rdrand' --cpus 2 --timeout 60 \
	  --require 'kernel placement virtual=entropy unavailable physical=loader' \
	  --require 'Fortuna RDSEED=0 RDRAND=0 fallback=0 seeded=0' \
	  --expect '$(SEED_RESULT)'

test: test-libc-network

.PHONY: test-network-source-audit
test-network-source-audit:
	$(PYTHON) tools/network_source_audit.py --output "$(BUILD_DIR)/network/source-audit.json"

.PHONY: test-network-contracts
test: test-network-contracts
test-network-contracts: test-network-source-audit
	$(PYTHON) tests/network_source_audit_test.py
	$(HOST_CXX) -std=c++20 -ffreestanding -Wall -Wextra -Werror -I. -Iinclude -fsyntax-only tests/network_contract_layout.cpp
	$(CXX) -std=c++20 -ffreestanding -Wall -Wextra -Werror -nostdinc -isystem "$(shell $(CXX) -print-file-name=include)" -Iuserspace/include -Iinclude -I. -fsyntax-only tests/network_contract_layout.cpp

.PHONY: test-network-runtime
test-network-runtime: $(BUILD_DIR)/tests/network_runtime_test
	$<
$(BUILD_DIR)/tests/network_runtime_test: tests/network_runtime_test.cpp $(wildcard userspace/services/network/*.hpp) $(wildcard data/driver-sdk/include/tunix/driver/*.hpp)
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -pthread -I. -Iinclude -DNETWORK_HOST_TEST -fsanitize=address,undefined -fno-pie -no-pie "$<" -o "$@"

.PHONY: test-network-runtime-tsan
test-network-runtime-tsan:
	@mkdir -p "$(BUILD_DIR)/tests"
	$(HOST_CXX) -std=c++20 -O1 -g -Wall -Wextra -Werror -pthread -I. -Iinclude -DNETWORK_HOST_TEST -fsanitize=thread -fno-pie -no-pie tests/network_runtime_test.cpp -o "$(BUILD_DIR)/tests/network_runtime_tsan"
	"$(BUILD_DIR)/tests/network_runtime_tsan"
test: test-network-runtime

.PHONY: test-network-nic-queue
test-network-nic-queue: $(BUILD_DIR)/tests/network_nic_queue_test
	$<
$(BUILD_DIR)/tests/network_nic_queue_test: tests/network_nic_queue_test.cpp include/tunix/nic_queue.h $(wildcard userspace/services/network/*.hpp) $(wildcard data/driver-sdk/include/tunix/driver/*.hpp)
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -pthread -I. -Iinclude -DNETWORK_HOST_TEST -fsanitize=address,undefined -fno-pie -no-pie "$<" -o "$@"
test: test-network-nic-queue

.PHONY: test-network-nic-queue-tsan
test-network-nic-queue-tsan:
	@mkdir -p "$(BUILD_DIR)/tests"
	$(HOST_CXX) -std=c++20 -O1 -g -Wall -Wextra -Werror -pthread -I. -Iinclude -DNETWORK_HOST_TEST -fsanitize=thread -fno-pie -no-pie tests/network_nic_queue_test.cpp -o "$(BUILD_DIR)/tests/network_nic_queue_tsan"
	"$(BUILD_DIR)/tests/network_nic_queue_tsan"

.PHONY: test-e1000-queue
test-e1000-queue: $(BUILD_DIR)/tests/e1000_queue_test
	$<
$(BUILD_DIR)/tests/e1000_queue_test: tests/e1000_queue_test.cpp userspace/services/nic/e1000_queue.hpp include/tunix/e1000_queue_layout.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -I. -Iinclude -fsanitize=address,undefined -fno-pie -no-pie "$<" -o "$@"
test: test-e1000-queue

.PHONY: nic-multi-images test-nic-multi test-nic-multi-uefi
NIC_TEST_CPUS ?= 2
NIC_TEST_DHCP6_BINDINGS ?= 1
nic-multi-images: check-qemu
	$(MAKE) disk disk-uefi check-gpr BUILD_DIR="$(BUILD_DIR)/nic-multi" IOMMU_BOOT=1 IOMMU_LAB=0 IOMMU_USER_LAB=0 PCI_RESOURCES=0 NIC_LAB=0 NIC_BOOT_TEST=1 NIC_MULTI_TEST=1 BASH=0 SELF_TESTS=0 SCHED_DEBUG=0
test-nic-multi test-nic-multi-uefi: nic-multi-images
	PYTHONDONTWRITEBYTECODE=1 $(PYTHON) tools/nic_test.py --normal --multi --owners "$(NETWORK_OWNERS)" --cpus "$(NIC_TEST_CPUS)" --dhcp6-bindings "$(NIC_TEST_DHCP6_BINDINGS)" $(if $(filter 1,$(NIC_TEST_MULTI_UNIT)),--multi-unit) --vendor "$(IOMMU_TEST_VENDOR)" $(if $(filter %-uefi,$@),--uefi --ovmf-code "$(OVMF_CODE)" --ovmf-vars "$(OVMF_VARS)") --disk "$(BUILD_DIR)/nic-multi/images/tunix$(if $(filter %-uefi,$@),-uefi).img" --output "$(BUILD_DIR)/nic-multi/results"

.PHONY: test-network-nic-transport
test: test-network-nic-transport
test-network-nic-transport: $(BUILD_DIR)/tests/network_nic_transport_test
	$<
	$< shared
$(BUILD_DIR)/tests/network_nic_transport_test: tests/network_nic_transport_test.cpp userspace/services/nic/hardware_queue.hpp userspace/services/nic/e1000_queue.hpp include/tunix/e1000_queue_layout.hpp userspace/services/nic/shared.hpp userspace/services/directional_event.hpp $(wildcard userspace/services/network/*.hpp) $(wildcard data/driver-sdk/include/tunix/driver/*.hpp) include/tunix/nic_queue.h $(wildcard userspace/services/nic/virtio/*.hpp) include/tunix/virtio_net_layout.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -I. -Iinclude -fsanitize=address,undefined -fno-pie -no-pie "$<" -o "$@"

.PHONY: test-network-internet
test: test-network-internet
test-network-internet: $(BUILD_DIR)/tests/network_internet_test
	$<
$(BUILD_DIR)/tests/network_internet_test: tests/network_internet_test.cpp tests/network_internet_owner_test.hpp include/tunix/network_management.h $(wildcard userspace/services/network/internet/*.hpp) userspace/services/network/configuration/buffer.hpp userspace/services/network/fragments.hpp userspace/services/network/neighbor_index.hpp userspace/services/network/path_mtu_cache.hpp userspace/services/network/byte_budget.hpp userspace/services/network/quote_history.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -I. -Iinclude -DNETWORK_HOST_TEST -fsanitize=address,undefined -fno-pie -no-pie "$<" -o "$@"

.PHONY: test-network-internet-live test-network-internet-live-uefi
test-network-internet-live: test-nic-multi
test-network-internet-live-uefi: test-nic-multi-uefi

.PHONY: test-internet-peer
test: test-internet-peer
test-internet-peer:
	PYTHONDONTWRITEBYTECODE=1 $(PYTHON) tests/internet_peer_test.py

.PHONY: test-network-udp test-network-udp-tsan
test: test-network-udp
test-network-udp: $(BUILD_DIR)/tests/network_udp_test
	$<
$(BUILD_DIR)/tests/network_udp_test: tests/network_udp_test.cpp $(wildcard userspace/services/network/udp/*.hpp) userspace/services/network/packet_pool.hpp userspace/services/network/internet/wire.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -pthread -I. -Iinclude -DNETWORK_HOST_TEST -fsanitize=address,undefined -fno-pie -no-pie "$<" -o "$@"
test-network-udp-tsan:
	@mkdir -p "$(BUILD_DIR)/tests"
	$(HOST_CXX) -std=c++20 -O1 -g -Wall -Wextra -Werror -pthread -I. -Iinclude -DNETWORK_HOST_TEST -fsanitize=thread -fno-pie -no-pie tests/network_udp_test.cpp -o "$(BUILD_DIR)/tests/network_udp_tsan"
	"$(BUILD_DIR)/tests/network_udp_tsan"

.PHONY: test-network-udp-server
test: test-network-udp-server
test-network-udp-server: $(BUILD_DIR)/tests/network_udp_server_test
	$<
$(BUILD_DIR)/tests/network_udp_server_test: tests/network_udp_server_test.cpp $(wildcard userspace/services/network/udp/*.hpp) userspace/services/network/socket_ids.hpp include/tunix/network_socket.hpp userspace/services/network/socket_table.hpp userspace/services/owner_table.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -pthread -I. -Iinclude -fsanitize=address,undefined -fno-pie -no-pie "$<" -o "$@"

.PHONY: test-network-udp-peer
test: test-network-udp-peer
test-network-udp-peer:
	PYTHONDONTWRITEBYTECODE=1 $(PYTHON) tests/udp_peer_test.py

.PHONY: test-network-tcp
test: test-network-tcp
test-network-tcp: $(BUILD_DIR)/tests/network_tcp_test
	$<
$(BUILD_DIR)/tests/network_tcp_test: tests/network_tcp_test.cpp $(wildcard userspace/services/network/tcp/*.hpp) userspace/services/network/internet/wire.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -I. -Iinclude -DNETWORK_HOST_TEST -fsanitize=address,undefined -fno-pie -no-pie "$<" -o "$@"

.PHONY: test-network-tcp-connection
test: test-network-tcp-connection
test-network-tcp-connection: $(BUILD_DIR)/tests/network_tcp_connection_test
	$<
$(BUILD_DIR)/tests/network_tcp_connection_test: tests/network_tcp_connection_test.cpp $(wildcard userspace/services/network/tcp/*.hpp) userspace/services/network/internet/wire.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -I. -fsanitize=address,undefined -fno-pie -no-pie "$<" -o "$@"

.PHONY: test-network-tcp-server
test: test-network-tcp-server
test-network-tcp-server: $(BUILD_DIR)/tests/network_tcp_server_test
	$<
$(BUILD_DIR)/tests/network_tcp_server_test: tests/network_tcp_server_test.cpp $(wildcard userspace/services/network/tcp/*.hpp) userspace/services/network/socket_ids.hpp include/tunix/network_socket.hpp userspace/services/network/socket_table.hpp userspace/services/owner_table.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -pthread -I. -Iinclude -fsanitize=address,undefined -fno-pie -no-pie "$<" -o "$@"

.PHONY: test-network-tcp-peer prepare-network-freebsd-peer test-network-tcp-linux test-network-tcp-freebsd
test: test-network-tcp-peer
test-network-tcp-peer:
	PYTHONDONTWRITEBYTECODE=1 $(PYTHON) tests/tcp_peer_test.py
prepare-network-freebsd-peer:
	$(PYTHON) tools/prepare_freebsd_tcp_peer.py --directory "$(BUILD_DIR)/network-peers"
test-network-tcp-linux: nic-multi-images
	unshare -Urn $(PYTHON) tools/nic_test.py --normal --multi --vendor "$(IOMMU_TEST_VENDOR)" --tcp-peer linux --disk "$(BUILD_DIR)/nic-multi/images/tunix.img" --output "$(BUILD_DIR)/nic-multi/linux-results"
test-network-tcp-freebsd: nic-multi-images prepare-network-freebsd-peer
	$(PYTHON) tools/nic_test.py --normal --multi --vendor "$(IOMMU_TEST_VENDOR)" --tcp-peer freebsd --tcp-peer-directory "$(BUILD_DIR)/network-peers" --disk "$(BUILD_DIR)/nic-multi/images/tunix.img" --output "$(BUILD_DIR)/nic-multi/freebsd-results"

.PHONY: test-network-direct
test: test-network-direct
test-network-direct: $(BUILD_DIR)/tests/network_direct_test
	$<
$(BUILD_DIR)/tests/network_direct_test: tests/network_direct_test.cpp userspace/services/network/direct/owner.hpp include/tunix/internal/object_index.hpp include/tunix/network_direct.hpp include/tunix/network_socket.hpp include/tunix/service_io.h
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -I. -Iinclude -fsanitize=address,undefined -fno-pie -no-pie "$<" -o "$@"

.PHONY: test-network-owner-ids
test: test-network-owner-ids test-network-placement-runner test-network-tcp-directory test-network-listener
.PHONY: test-network-listener
test-network-listener: $(BUILD_DIR)/tests/network_listener_test
	$<
$(BUILD_DIR)/tests/network_listener_test: tests/network_listener_test.cpp userspace/services/network/tcp/listener.hpp userspace/services/network/tcp/tuple.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -pthread -I. -fsanitize=address,undefined -fno-pie -no-pie "$<" -o "$@"
.PHONY: test-network-tcp-directory
test-network-tcp-directory: $(BUILD_DIR)/tests/network_tcp_directory_test
	$<
$(BUILD_DIR)/tests/network_tcp_directory_test: tests/network_tcp_directory_test.cpp $(wildcard userspace/services/network/tcp/*.hpp) include/tunix/internal/object_index.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -pthread -I. -Iinclude -fsanitize=address,undefined -fno-pie -no-pie "$<" -o "$@"
.PHONY: test-network-placement-runner
test-network-placement-runner:
	PYTHONDONTWRITEBYTECODE=1 $(PYTHON) tests/network_placement_runner_test.py
test-network-owner-ids: $(BUILD_DIR)/tests/network_owner_ids_test
	$<
$(BUILD_DIR)/tests/network_owner_ids_test: tests/network_owner_ids_test.cpp userspace/services/network/socket_ids.hpp userspace/services/network/owner_matrix.hpp userspace/services/network/owner_queue.hpp userspace/services/network/growing_owner_queue.hpp userspace/services/network/byte_budget.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -pthread -I. -fsanitize=address,undefined -fno-pie -no-pie "$<" -o "$@"

.PHONY: test-virtio-split-queue
test: test-virtio-split-queue
test-virtio-split-queue: $(BUILD_DIR)/tests/virtio_split_queue_test
	$<
$(BUILD_DIR)/tests/virtio_split_queue_test: tests/virtio_split_queue_test.cpp userspace/services/virtio/split_queue.hpp include/tunix/virtio_ring_layout.hpp include/tunix/virtio_net_layout.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -I. -Iinclude -fsanitize=address,undefined -fno-pie -no-pie "$<" -o "$@"

.PHONY: test-virtio-pci
test: test-virtio-pci
test-virtio-pci: $(BUILD_DIR)/tests/virtio_pci_test
	$<
$(BUILD_DIR)/tests/virtio_pci_test: tests/virtio_pci_test.cpp kernel/include/kernel/pci_msix.hpp kernel/include/kernel/virtio_pci.hpp include/tunix/virtio_net_layout.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -I. -Iinclude -fsanitize=address,undefined -fno-pie -no-pie "$<" -o "$@"

.PHONY: test-nic-queue-layout
test: test-nic-queue-layout
test-nic-queue-layout: $(BUILD_DIR)/tests/nic_queue_layout_test
	$<
$(BUILD_DIR)/tests/nic_queue_layout_test: tests/nic_queue_layout_test.cpp kernel/include/kernel/nic_queue_layout.hpp include/tunix/nic_queue.h
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -I. -fsanitize=address,undefined -fno-pie -no-pie "$<" -o "$@"

.PHONY: test-virtio-pair
test: test-virtio-pair
test-virtio-pair: $(BUILD_DIR)/tests/virtio_pair_test
	$<
$(BUILD_DIR)/tests/virtio_pair_test: tests/virtio_pair_test.cpp userspace/services/nic/virtio/pair.hpp userspace/services/virtio/split_queue.hpp include/tunix/virtio_ring_layout.hpp include/tunix/virtio_net_layout.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -I. -Iinclude -fsanitize=address,undefined -fno-pie -no-pie "$<" -o "$@"

.PHONY: test-device-message
test: test-device-message
test-device-message: $(BUILD_DIR)/tests/device_message_test
	$<
$(BUILD_DIR)/tests/device_message_test: tests/device_message_test.cpp kernel/include/kernel/device_message.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -I. -fsanitize=address,undefined -fno-pie -no-pie "$<" -o "$@"

.PHONY: test-device-provider-bar
test: test-device-provider-bar
test-device-provider-bar: $(BUILD_DIR)/tests/device_provider_bar_test
	$<
$(BUILD_DIR)/tests/device_provider_bar_test: tests/device_provider_bar_test.cpp \
    kernel/include/kernel/device_provider.hpp kernel/include/kernel/render_resources.hpp \
    kernel/include/kernel/pci_msix.hpp include/tunix/render_memory.h include/tunix/display_surface.h
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -Ikernel/include -Iinclude -fsanitize=address,undefined -fno-pie -no-pie "$<" -o "$@"

.PHONY: test-segmented-slots
test: test-segmented-slots
test-segmented-slots: $(BUILD_DIR)/tests/segmented_slots_test
	$<
$(BUILD_DIR)/tests/segmented_slots_test: tests/segmented_slots_test.cpp kernel/include/kernel/segmented_slots.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -pthread -Ikernel/include -fsanitize=address,undefined -fno-pie -no-pie "$<" -o "$@"

# Real multiqueue TAP traffic in a temporary, unprivileged network namespace.
# Builds and all host work remain on the host; no host interfaces/routes change.
NIC_MQ_MODEL ?= mixed
NIC_TEST_QUEUES ?= $(NETWORK_OWNERS)
NIC_TEST_VIRTIO_RX_DEPTH ?= 256
NIC_TEST_VIRTIO_TX_DEPTH ?= 256
.PHONY: test-nic-mq test-nic-mq-uefi
test-nic-mq test-nic-mq-uefi:
	$(MAKE) nic-multi-images NIC_QUEUE_PAIRS="$(NIC_TEST_QUEUES)"
	unshare -Urn env PYTHONDONTWRITEBYTECODE=1 $(PYTHON) tools/nic_test.py --normal --multi --owners "$(NETWORK_OWNERS)" --cpus "$(NIC_TEST_CPUS)" --nic-model "$(NIC_MQ_MODEL)" --queues "$(NIC_TEST_QUEUES)" --expected-groups "$(NIC_TEST_QUEUES)" --virtio-rx-depth "$(NIC_TEST_VIRTIO_RX_DEPTH)" --virtio-tx-depth "$(NIC_TEST_VIRTIO_TX_DEPTH)" --vendor "$(IOMMU_TEST_VENDOR)" $(if $(filter 1,$(NIC_TEST_MULTI_UNIT)),--multi-unit) $(if $(filter %-uefi,$@),--uefi --ovmf-code "$(OVMF_CODE)" --ovmf-vars "$(OVMF_VARS)") --disk "$(BUILD_DIR)/nic-multi/images/tunix$(if $(filter %-uefi,$@),-uefi).img" --output "$(BUILD_DIR)/nic-multi/mq-results"

.PHONY: network-benchmark-images
network-benchmark-images: NETWORK_BENCH_WAIT = $(if $(filter waitpkg,$(NETWORK_BENCH_BACKEND)),4,3)
network-benchmark-images: check-qemu
	$(MAKE) disk BUILD_DIR="$(BUILD_DIR)/network-benchmark" IOMMU_BOOT=1 IOMMU_LAB=0 IOMMU_USER_LAB=0 NIC_LAB=0 NIC_BOOT_TEST=0 NIC_MULTI_TEST=0 NETWORK_BENCHMARK=1 NETWORK_BENCH_WAIT="$(NETWORK_BENCH_WAIT)" NIC_QUEUE_PAIRS="$(NETWORK_OWNERS)" PERF_TESTS=1 SELF_TESTS=0 SCHED_DEBUG=0 BASH=0

.PHONY: test-network-benchmark-runner
test: test-network-benchmark-runner
test-network-benchmark-runner:
	PYTHONDONTWRITEBYTECODE=1 $(PYTHON) tests/network_benchmark_test.py

NETWORK_BENCH_VCPU_CPUS ?= 1,2
NETWORK_BENCH_HELPER_CPUS ?= 0,8,16,24
NETWORK_BENCH_BACKEND ?= $(QEMU_WAIT_PROFILE)
NETWORK_BENCH_VENDOR ?= amd
NETWORK_BENCH_OUTPUT ?= $(BUILD_DIR)/network-benchmark/results
.PHONY: benchmark-network
benchmark-network: network-benchmark-images $(BUILD_DIR)/network-benchmark-peer
	unshare -Urn env PYTHONDONTWRITEBYTECODE=1 $(PYTHON) tools/network_benchmark.py --disk "$(BUILD_DIR)/network-benchmark/images/tunix.img" --peer "$(BUILD_DIR)/network-benchmark-peer" --owners "$(NETWORK_OWNERS)" --vcpu-cpus "$(NETWORK_BENCH_VCPU_CPUS)" --helper-cpus "$(NETWORK_BENCH_HELPER_CPUS)" --require-backend "$(NETWORK_BENCH_BACKEND)" --family "$(NETWORK_BENCH_FAMILY)" --vendor "$(NETWORK_BENCH_VENDOR)" --output "$(NETWORK_BENCH_OUTPUT)"

$(BUILD_DIR)/network-benchmark-peer: tools/network_benchmark_peer.c
	@mkdir -p "$(@D)"
	$(CC) -O2 -Wall -Wextra -Werror -pthread "$<" -o "$@"

# Native host checksum qualification uses the admitted userspace AVX2 baseline.
.PHONY: test-network-checksum-avx2
test: test-network-checksum-avx2
test-network-checksum-avx2: $(BUILD_DIR)/tests/network_internet_avx2_test
	$<
$(BUILD_DIR)/tests/network_internet_avx2_test: tests/network_internet_test.cpp tests/network_internet_owner_test.hpp include/tunix/network_management.h $(wildcard userspace/services/network/internet/*.hpp) userspace/services/network/fragments.hpp userspace/services/network/neighbor_index.hpp userspace/services/network/path_mtu_cache.hpp userspace/services/network/byte_budget.hpp userspace/services/network/quote_history.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -I. -Iinclude -DNETWORK_HOST_TEST -DTUNIX_NETWORK_CHECKSUM_AVX2=1 -mavx2 -fsanitize=address,undefined -fno-pie -no-pie "$<" -o "$@"

NETWORK_CHECKSUM_CPU ?= 1
.PHONY: benchmark-network-checksum
benchmark-network-checksum: $(BUILD_DIR)/network-checksum-reference $(BUILD_DIR)/network-checksum-avx2
	@for repeat in 1 2 3 4 5; do \
	  taskset -c "$(NETWORK_CHECKSUM_CPU)" "$(BUILD_DIR)/network-checksum-reference" || exit $$?; \
	  taskset -c "$(NETWORK_CHECKSUM_CPU)" "$(BUILD_DIR)/network-checksum-avx2" || exit $$?; \
	done
$(BUILD_DIR)/network-checksum-reference $(BUILD_DIR)/network-checksum-avx2: tools/network_checksum_benchmark.cpp userspace/services/network/internet/wire.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -Wall -Wextra -Werror -march=x86-64-v3 -I. -DTUNIX_NETWORK_CHECKSUM_AVX2=$(if $(findstring reference,$@),0,1) "$<" -o "$@"

.PHONY: test-network-id-history
test: test-network-id-history
test-network-id-history: $(BUILD_DIR)/tests/network_id_history_test
	$<
$(BUILD_DIR)/tests/network_id_history_test: tests/network_id_history_test.cpp userspace/services/network/internet/id_history.hpp userspace/services/network/internet/identification.hpp userspace/services/network/configuration/buffer.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -I. -fsanitize=address,undefined -fno-pie -no-pie "$<" -o "$@"

.PHONY: test-network-interfaces
test: test-network-interfaces
test-network-interfaces: $(BUILD_DIR)/tests/network_interfaces_test
	$<
$(BUILD_DIR)/tests/network_interfaces_test: tests/network_interfaces_test.cpp userspace/services/network/configuration/interfaces.hpp userspace/services/network/configuration/buffer.hpp userspace/services/network/internet/routes.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -I. -fsanitize=address,undefined -fno-pie -no-pie "$<" -o "$@"

.PHONY: test-network-ifquery
test: test-network-ifquery
test-network-ifquery: $(BUILD_DIR)/tests/network_ifquery
	$(PYTHON) tests/network_ifquery_test.py "$<"
$(BUILD_DIR)/tests/network_ifquery: userspace/tools/network_config.cpp userspace/services/network/configuration/interfaces.hpp userspace/services/network/configuration/buffer.hpp userspace/services/network/internet/routes.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -DNETWORK_CONFIG_HOST_TEST -fsanitize=address,undefined -fno-pie -no-pie "$<" -o "$@"

.PHONY: test-network-configuration
test: test-network-configuration
test-network-configuration: $(BUILD_DIR)/tests/network_configuration_test
	$<
$(BUILD_DIR)/tests/network_configuration_test: tests/network_configuration_test.cpp $(wildcard userspace/services/network/management/*.hpp) $(wildcard userspace/services/network/autoconf/*.hpp) include/tunix/network_management.h $(wildcard userspace/services/network/internet/*.hpp) $(wildcard userspace/services/network/configuration/*.hpp) userspace/services/network/fragments.hpp userspace/services/network/neighbor_index.hpp userspace/services/network/path_mtu_cache.hpp userspace/services/network/byte_budget.hpp userspace/services/network/quote_history.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -I. -Iinclude -fsanitize=address,undefined -fno-pie -no-pie "$<" -o "$@"

# Production-root startup, installed administration tools, and the real 120s
# recovery interval. No shortened NIC fixture recovery policy is selected.
.PHONY: test-network-configuration-root
test-network-configuration-root: busybox-root-images
	$(PYTHON) tools/ahci_test.py --vendor "$(IOMMU_TEST_VENDOR)" --profile root --shell --shell-kind busybox --one-disk --nic --network-recovery \
	  --executables "$(BUILD_DIR)/busybox-root/userspace" --disk "$(BUILD_DIR)/busybox-root/images/tunix.img" --output "$(BUILD_DIR)/busybox-root/network-results"

.PHONY: test-httpget
test: test-httpget
test-httpget: $(BUILD_DIR)/tests/httpget
	$(PYTHON) tests/httpget_test.py "$<"
$(BUILD_DIR)/tests/httpget: userspace/tools/httpget.cpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -DHTTPGET_STANDALONE -fsanitize=address,undefined -fno-pie -no-pie "$<" -o "$@"

.PHONY: test-httpget-live test-httpget-live-uefi test-httpget-ipv6 test-httpget-ipv6-uefi
test-httpget-live test-httpget-live-uefi test-httpget-ipv6 test-httpget-ipv6-uefi: busybox-root-images
	$(PYTHON) tools/ahci_test.py --vendor "$(IOMMU_TEST_VENDOR)" --profile root --shell --shell-kind busybox --one-disk --nic --httpget $(if $(filter test-httpget-ipv6%,$@),--httpget-ipv6) --httpget-size-mib "$(or $(HTTPGET_SIZE_MIB),8)" $(if $(filter 1,$(HTTPGET_PROFILE)),--httpget-profile) $(if $(filter 1,$(HTTPGET_CAPTURE)),--httpget-capture) $(if $(filter 1,$(HTTPGET_OWNER_PROFILE)),--httpget-owner-profile) $(if $(HTTPGET_NIC),--httpget-nic $(HTTPGET_NIC)) \
	  $(if $(filter %-uefi,$@),--uefi --ovmf-code "$(OVMF_CODE)" --ovmf-vars "$(OVMF_VARS)") \
	  --executables "$(BUILD_DIR)/busybox-root/userspace" --disk "$(BUILD_DIR)/busybox-root/images/tunix$(if $(filter %-uefi,$@),-uefi).img" --output "$(BUILD_DIR)/busybox-root/httpget$(if $(filter test-httpget-ipv6%,$@),-ipv6)-results"

.PHONY: test-fsbench
test: test-fsbench
test-fsbench: $(BUILD_DIR)/tests/fsbench
	$(PYTHON) tests/fsbench_test.py "$<"
$(BUILD_DIR)/tests/fsbench: userspace/tools/fsbench.cpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -DFSBENCH_STANDALONE -fsanitize=address,undefined -fno-pie -no-pie "$<" -o "$@"

.PHONY: benchmark-storage
# Storage/resize benchmarks deliberately omit the general PERF_TESTS payload.
# Useful for comparing cold allocations separately from host KVM demand faults.
STORAGE_GUEST_ARGS = $(if $(STORAGE_BENCH_VOLUME_MIB),--volume-mib "$(STORAGE_BENCH_VOLUME_MIB)") \
  $(if $(filter 1,$(STORAGE_BENCH_PREALLOC)),--preallocate-memory) \
  $(if $(STORAGE_BENCH_MEMORY_MIB),--memory-mib "$(STORAGE_BENCH_MEMORY_MIB)")
# These fixtures read physical counters via qtest using link-time ELF addresses.
benchmark-storage test-ext4-pressure test-storage-crash: export KASLR = 0
benchmark-storage: export LTO_DEFAULT = 1
benchmark-storage: ROOT_TRANSPORT = $(or $(STORAGE_BENCH_TRANSPORT),ahci)
benchmark-storage: busybox-root-images
	$(PYTHON) tools/ahci_test.py --vendor "$(IOMMU_TEST_VENDOR)" --transport "$(or $(STORAGE_BENCH_TRANSPORT),ahci)" --profile root --root-fs "$(ROOT_FS)" --root-options "$(ROOT_OPTIONS)" --shell --shell-kind busybox --one-disk --nic --fsbench $(STORAGE_GUEST_ARGS) $(if $(STORAGE_BENCH_CPUS),--build-cpus "$(STORAGE_BENCH_CPUS)") $(if $(filter 1,$(STORAGE_BENCH_PROFILE)),--fsbench-profile) $(if $(filter 1,$(STORAGE_BENCH_MIXED)),--fsbench-mixed) $(if $(filter 1,$(STORAGE_BENCH_SYNC4K)),--fsbench-sync4k) $(foreach setting,$(STORAGE_BENCH_SYSCTL),--sysctl "$(setting)") $(if $(STORAGE_BENCH_LARGE),--fsbench-large "$(STORAGE_BENCH_LARGE)") $(if $(STORAGE_BENCH_STREAMS),--fsbench-streams "$(STORAGE_BENCH_STREAMS)") $(if $(STORAGE_BENCH_VCPU_PINS),--vcpu-pins "$(STORAGE_BENCH_VCPU_PINS)") $(if $(STORAGE_BENCH_HELPER_CPUS),--helper-cpus "$(STORAGE_BENCH_HELPER_CPUS)") --io-profile --executables "$(BUILD_DIR)/busybox-root/userspace" --disk "$(BUILD_DIR)/busybox-root/images/tunix.img" --output "$(or $(STORAGE_BENCH_OUTPUT),$(BUILD_DIR)/storage-benchmark)"

# Deliberately smaller than a single stream. Exercise clean and dirty
# eviction with demand-grown descriptors, never an artificial cache limit.
.PHONY: test-ext4-pressure
test-ext4-pressure: export LTO_DEFAULT = 1
test-ext4-pressure: ROOT_TRANSPORT = $(or $(STORAGE_BENCH_TRANSPORT),nvme)
test-ext4-pressure: busybox-root-images
	@set -e; for workload in ordered,fast_commit writeback,fast_commit journal concurrent metadata growth; do \
	  mode=$$workload; ram=256; args='--fsbench-large 320'; \
	  if test "$$workload" = concurrent; then \
	    mode=ordered,fast_commit; args='--fsbench-large 512 --fsbench-streams 8'; \
	  elif test "$$workload" = metadata; then \
	    mode=ordered,fast_commit; args='--fsbench-large 288 --fsbench-mixed'; \
	  elif test "$$workload" = growth; then \
	    mode=ordered,fast_commit; ram=2048; args='--fsbench-large 3072 --fsbench-streams 1'; \
	  fi; \
	  $(PYTHON) tools/ahci_test.py --vendor "$(IOMMU_TEST_VENDOR)" --transport "$(ROOT_TRANSPORT)" \
	    --profile root --root-fs ext4 --root-options "rw,data=$$mode" \
	    --shell --shell-kind busybox --one-disk --nic --io-profile --fsbench \
	    --memory-mib $$ram $$args $(if $(filter 1,$(EXT4_KEEP_IMAGES)),,--fsbench-scratch) \
	    $(if $(STORAGE_BENCH_VCPU_PINS),--vcpu-pins "$(STORAGE_BENCH_VCPU_PINS)") \
	    $(if $(STORAGE_BENCH_HELPER_CPUS),--helper-cpus "$(STORAGE_BENCH_HELPER_CPUS)") \
	    --executables "$(BUILD_DIR)/busybox-root/userspace" \
	    --disk "$(BUILD_DIR)/busybox-root/images/tunix.img" \
	    --output "$(BUILD_DIR)/ext4-pressure/$${workload%%,*}"; \
	done

.PHONY: test-storage-crash
test-storage-crash: busybox-root-images
	$(PYTHON) tools/ahci_test.py --vendor "$(IOMMU_TEST_VENDOR)" --transport "$(ROOT_TRANSPORT)" --profile root --root-fs "$(ROOT_FS)" --root-options "$(ROOT_OPTIONS)" --shell --shell-kind busybox --one-disk --nic --fsbench --fsbench-crash \
	  --executables "$(BUILD_DIR)/busybox-root/userspace" --disk "$(BUILD_DIR)/busybox-root/images/tunix.img" --output "$(BUILD_DIR)/storage-crash"

.PHONY: test-storage-metrics
test: test-storage-metrics
test-storage-metrics:
	$(PYTHON) tests/storage_metrics_test.py

.PHONY: test-cache-readahead
test: test-cache-readahead
test-cache-readahead: $(BUILD_DIR)/tests/cache_readahead_test
	$<
$(BUILD_DIR)/tests/cache_readahead_test: tests/cache_readahead_test.cpp kernel/include/kernel/cache_readahead.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-pie -no-pie -Ikernel/include "$<" -o "$@"

.PHONY: test-page-index
test: test-page-index
test-page-index: $(BUILD_DIR)/tests/page_index_test
	$<
$(BUILD_DIR)/tests/page_index_test: tests/page_index_test.cpp kernel/include/kernel/page_index.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-pie -no-pie -Ikernel/include -Iinclude "$<" -o "$@"

.PHONY: test-file-layout
test: test-file-layout
test-file-layout: $(BUILD_DIR)/tests/file_layout_test
	$<
$(BUILD_DIR)/tests/file_layout_test: tests/file_layout_test.cpp kernel/include/kernel/file_layout.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-pie -no-pie -Ikernel/include -Iinclude "$<" -o "$@"

.PHONY: test-ext2-concurrency
test: test-ext2-concurrency test-ext4 test-ext4-concurrency
test-ext2-concurrency: test-ext2 $(BUILD_DIR)/tests/ext2_concurrency_test
	timeout 120 "$(BUILD_DIR)/tests/ext2_concurrency_test" "$(BUILD_DIR)/tests/ext2/1024/ext2.raw" "$(BUILD_DIR)/tests/ext2/1024/concurrent.raw"
	e2fsck -fn "$(BUILD_DIR)/tests/ext2/1024/concurrent.raw"
	timeout 120 "$(BUILD_DIR)/tests/ext2_concurrency_test" "$(BUILD_DIR)/tests/ext2/1024/ext2.raw" "$(BUILD_DIR)/tests/ext2/1024/concurrent-buffered.raw" buffered
	e2fsck -fn "$(BUILD_DIR)/tests/ext2/1024/concurrent-buffered.raw"

.PHONY: test-ext4-concurrency
test-ext4-concurrency: $(BUILD_DIR)/tests/ext2_concurrency_test
	@set -eu; dir="$(BUILD_DIR)/tests/ext4-writers"; mkdir -p "$$dir"; \
	for size in 1024 4096; do \
	  rm -f "$$dir/base"; truncate -s 64M "$$dir/base"; \
	  mkfs.ext4 -Fq -b "$$size" -g 1024 -O fast_commit "$$dir/base"; \
	  for mode in ordered writeback journal; do \
	    timeout 120 "$<" "$$dir/base" "$$dir/output" "$$mode"; \
	    e2fsck -fn "$$dir/output"; \
	  done; \
	done

.PHONY: test-ext2-reclaim-large
$(BUILD_DIR)/tests/ext2_reclaim_benchmark: tests/ext2_reclaim_benchmark.cpp $(EXT_FS_SOURCES) $(EXT_FS_HEADERS)
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -Ikernel/include -Iinclude $(filter %.cpp,$^) -o "$@"
test-ext2-reclaim-large: $(BUILD_DIR)/tests/ext2_reclaim_benchmark
	truncate -s 6G "$(BUILD_DIR)/tests/ext2-reclaim.raw"
	mke2fs -q -F -t ext2 -b 4096 -O none,filetype,ext_attr,sparse_super,large_file "$(BUILD_DIR)/tests/ext2-reclaim.raw"
	timeout 600 "$<" "$(BUILD_DIR)/tests/ext2-reclaim.raw"
	e2fsck -fn "$(BUILD_DIR)/tests/ext2-reclaim.raw"

.PHONY: test-ext2-reclaim-fragmented
test-ext2-reclaim-fragmented: $(BUILD_DIR)/tests/ext2_reclaim_benchmark
	truncate -s 6G "$(BUILD_DIR)/tests/ext2-reclaim-fragmented.raw"
	mke2fs -q -F -t ext2 -b 4096 -O none,filetype,ext_attr,sparse_super,large_file "$(BUILD_DIR)/tests/ext2-reclaim-fragmented.raw"
	timeout 600 "$<" "$(BUILD_DIR)/tests/ext2-reclaim-fragmented.raw" fragmented
	e2fsck -fn "$(BUILD_DIR)/tests/ext2-reclaim-fragmented.raw"

.PHONY: test-ext2-large-geometry test-ext2-large-directory
test-ext2-large-geometry: $(BUILD_DIR)/tests/ext2_reclaim_benchmark
	@set -eu; image=$$(mktemp "$(BUILD_DIR)/tests/ext2-geometry.XXXXXX"); \
	  trap 'rm -f "$$image"' EXIT; \
	  truncate -s 9G "$$image"; \
	  mke2fs -q -F -t ext2 -b 1024 -N 45000 -O none,filetype,ext_attr,sparse_super,large_file "$$image"; \
	  "$<" "$$image" geometry; \
	  e2fsck -fn "$$image"

test-ext2-large-directory: $(BUILD_DIR)/tests/ext2_reclaim_benchmark
	@set -eu; work=$$(mktemp -d "$(BUILD_DIR)/tests/ext2-directory.XXXXXX"); \
	  trap 'rm -rf "$$work"' EXIT; \
	  PYTHONDONTWRITEBYTECODE=1 $(PYTHON) tools/ext2_fixture.py --large-directory "$$work"; \
	  "$<" "$$work/large.raw" large-htree; \
	  e2fsck -fn "$$work/large.raw"

.PHONY: test-block-read
test: test-block-read
test-block-read: $(BUILD_DIR)/tests/block_read_test
	"$<"
$(BUILD_DIR)/tests/block_read_test: tests/block_read_test.cpp kernel/block/read.cpp tests/hardware_heap.cpp kernel/block/device.cpp kernel/block/request.cpp kernel/include/kernel/block_range.hpp kernel/include/kernel/block_device.hpp kernel/include/kernel/block.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-pie -no-pie -Iinclude -Ikernel/include tests/block_read_test.cpp kernel/block/read.cpp tests/hardware_heap.cpp kernel/block/device.cpp kernel/block/request.cpp -o "$@"

.PHONY: test-cache-policy
test: test-cache-policy
test-cache-policy: $(BUILD_DIR)/tests/cache_policy_test
	"$<"
$(BUILD_DIR)/tests/cache_policy_test: tests/cache_policy_test.cpp kernel/include/kernel/cache_policy.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-pie -no-pie -Ikernel/include "$<" -o "$@"

.PHONY: benchmark-storage-linux benchmark-storage-freebsd
STORAGE_PEER_ARGS = $(STORAGE_GUEST_ARGS) $(if $(filter 1,$(STORAGE_BENCH_MIXED)),--mixed) $(if $(filter 1,$(STORAGE_BENCH_SYNC4K)),--sync4k) $(if $(STORAGE_BENCH_STREAMS),--streams "$(STORAGE_BENCH_STREAMS)") \
  $(if $(STORAGE_BENCH_VCPU_PINS),--vcpu-pins "$(STORAGE_BENCH_VCPU_PINS)") \
  $(if $(STORAGE_BENCH_HELPER_CPUS),--helper-cpus "$(STORAGE_BENCH_HELPER_CPUS)")
benchmark-storage-linux: check-qemu
	$(PYTHON) tools/storage_peer.py --os linux $(STORAGE_PEER_ARGS) $(if $(STORAGE_PEER_DATA),--data "$(STORAGE_PEER_DATA)") --format "$(or $(STORAGE_PEER_FORMAT),ext2)" --transport "$(or $(STORAGE_BENCH_TRANSPORT),ahci)" --filesystem "$(or $(STORAGE_PEER_FS),ext2)" $(if $(filter 1,$(STORAGE_PEER_BUILTIN)),--builtin-kernel) $(if $(filter 1,$(STORAGE_PEER_SERIAL)),--serial-io) --output "$(or $(STORAGE_PEER_OUTPUT),$(BUILD_DIR)/storage-peer-linux)" $(if $(STORAGE_BENCH_LARGE),--large "$(STORAGE_BENCH_LARGE)") $(if $(filter 1,$(STORAGE_BENCH_PROFILE)),--profile-large) $(if $(STORAGE_PEER_KERNEL),--kernel "$(STORAGE_PEER_KERNEL)")
benchmark-storage-freebsd: check-qemu
	$(PYTHON) tools/storage_peer.py --os freebsd $(STORAGE_PEER_ARGS) --transport "$(or $(STORAGE_BENCH_TRANSPORT),ahci)" --output "$(or $(STORAGE_PEER_OUTPUT),$(BUILD_DIR)/storage-peer-freebsd)" $(if $(STORAGE_BENCH_LARGE),--large "$(STORAGE_BENCH_LARGE)") $(if $(filter 1,$(STORAGE_BENCH_PROFILE)),--profile-large)

.PHONY: test-block-write
test: test-block-write
test-block-write: $(BUILD_DIR)/tests/block_write_test
	$<
$(BUILD_DIR)/tests/block_write_test: tests/block_write_test.cpp kernel/block/write.cpp tests/hardware_heap.cpp kernel/block/device.cpp kernel/block/request.cpp kernel/include/kernel/block_range.hpp kernel/include/kernel/block_device.hpp kernel/include/kernel/block.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-pie -no-pie -Iinclude -Ikernel/include tests/block_write_test.cpp kernel/block/write.cpp tests/hardware_heap.cpp kernel/block/device.cpp kernel/block/request.cpp -o "$@"

.PHONY: test-writeback-state
test: test-writeback-state
test-writeback-state: $(BUILD_DIR)/tests/writeback_state_test
	$<
$(BUILD_DIR)/tests/writeback_state_test: tests/writeback_state_test.cpp tests/hardware_heap.cpp kernel/include/kernel/writeback_state.hpp include/tunix/internal/object_index.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -pthread -fsanitize=address,undefined -fno-pie -no-pie -Ikernel/include $< tests/hardware_heap.cpp -o "$@"


.PHONY: test-block-pipeline
test: test-block-pipeline
test-block-pipeline: $(BUILD_DIR)/tests/block_pipeline_test
	$(BUILD_DIR)/tests/block_pipeline_test
$(BUILD_DIR)/tests/block_pipeline_test: tests/block_pipeline_test.cpp kernel/block/read.cpp kernel/block/write.cpp tests/hardware_heap.cpp kernel/block/device.cpp kernel/block/request.cpp kernel/include/kernel/block_range.hpp kernel/include/kernel/block_device.hpp kernel/include/kernel/block.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-pie -no-pie -Iinclude -Ikernel/include tests/block_pipeline_test.cpp kernel/block/read.cpp kernel/block/write.cpp tests/hardware_heap.cpp kernel/block/device.cpp kernel/block/request.cpp -o "$@"

.PHONY: test-block-order
test: test-block-order
test-block-order: $(BUILD_DIR)/tests/block_order_test
	"$<"

$(BUILD_DIR)/tests/block_order_test: tests/block_order_test.cpp kernel/block/request.cpp kernel/block/queue.cpp kernel/include/kernel/block_order.hpp kernel/include/kernel/block.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-pie -no-pie -Ikernel/include tests/block_order_test.cpp kernel/block/request.cpp kernel/block/queue.cpp -o "$@"

.PHONY: test-block-large
test: test-block-large
test-block-large: $(BUILD_DIR)/tests/block_large_test
	"$<"

$(BUILD_DIR)/tests/block_large_test: tests/block_large_test.cpp kernel/block/read.cpp kernel/block/write.cpp tests/hardware_heap.cpp kernel/block/device.cpp kernel/block/request.cpp kernel/include/kernel/block_range.hpp kernel/include/kernel/block_device.hpp kernel/include/kernel/block.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-pie -no-pie -Iinclude -Ikernel/include tests/block_large_test.cpp kernel/block/read.cpp kernel/block/write.cpp tests/hardware_heap.cpp kernel/block/device.cpp kernel/block/request.cpp -o "$@"

.PHONY: test-rtl8169-control
test: test-rtl8169-control
RTL8169_CONTROL_SOURCES := tests/rtl8169_control_test.cpp kernel/drivers/net/rtl8169/control.cpp
test-rtl8169-control: $(BUILD_DIR)/tests/rtl8169_control_test
	$(BUILD_DIR)/tests/rtl8169_control_test
$(BUILD_DIR)/tests/rtl8169_control_test: $(RTL8169_CONTROL_SOURCES) kernel/include/kernel/drivers/rtl8169.hpp kernel/include/kernel/drivers/handoff.hpp include/tunix/hardware/rtl8169.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -Ikernel/include -Iinclude \
	  -fsanitize=address,undefined -fno-sanitize-recover=all $(RTL8169_CONTROL_SOURCES) -o "$@"

.PHONY: test-rtl8169-queue
test: test-rtl8169-queue
test-rtl8169-queue: $(BUILD_DIR)/tests/rtl8169_queue_test
	$(BUILD_DIR)/tests/rtl8169_queue_test
$(BUILD_DIR)/tests/rtl8169_queue_test: tests/rtl8169_queue_test.cpp userspace/services/nic/rtl8169/queue.hpp userspace/services/nic/rtl8169/firmware.hpp userspace/services/nic/rtl8169/device.hpp include/tunix/hardware/rtl8169.hpp third_party/rtl8169/rtl8168h-2.fw
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -Iinclude \
	  -fsanitize=address,undefined -fno-sanitize-recover=all "$<" -o "$@"

.PHONY: test-rtl8169-service-policy
test: test-rtl8169-service-policy
test-rtl8169-service-policy: $(BUILD_DIR)/tests/rtl8169_service_policy_test
	$(BUILD_DIR)/tests/rtl8169_service_policy_test
$(BUILD_DIR)/tests/rtl8169_service_policy_test: $(SERVICE_POLICY_SOURCES) kernel/include/kernel/rtl8169_policy.hpp include/tunix/hardware/rtl8169.hpp kernel/include/kernel/service_policy.hpp kernel/include/kernel/nic_policy.hpp include/tunix/e1000_queue_layout.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O1 -g -Wall -Wextra -Werror -Ikernel/include -Iinclude -DTUNIX_RTL8169_DRIVER=1 	  -fsanitize=address,undefined -fno-sanitize-recover=all $(SERVICE_POLICY_SOURCES) -o "$@"

.PHONY: test-iommu-fault-intake
test: test-iommu-fault-intake
test-iommu-fault-intake: $(BUILD_DIR)/tests/iommu_fault_intake_test
	$<
$(BUILD_DIR)/tests/iommu_fault_intake_test: tests/iommu_fault_intake_test.cpp kernel/include/kernel/iommu_fault_intake.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -Ikernel/include -fsanitize=address,undefined -fno-pie -no-pie "$<" -o "$@"

.PHONY: test-clock-page
test-clock-page: $(BUILD_DIR)/tests/clock_page_test
	$<
test: test-clock-page
$(BUILD_DIR)/tests/clock_page_test: tests/clock_page_test.cpp include/tunix/clock_page.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -I. -fsanitize=address,undefined -fno-pie -no-pie "$<" -o "$@"

.PHONY: test-directional-event
test-directional-event: $(BUILD_DIR)/tests/directional_event_test
	$<
test: test-directional-event
$(BUILD_DIR)/tests/directional_event_test: tests/directional_event_test.cpp data/driver-sdk/include/tunix/driver/directional_event.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -I. -Iinclude -fsanitize=address,undefined -fno-pie -no-pie "$<" -o "$@"

.PHONY: test-netcat
test: test-netcat
test-netcat: $(BUILD_DIR)/tests/netcat
	$(PYTHON) tests/netcat_test.py "$<"
$(BUILD_DIR)/tests/netcat: userspace/tools/netcat.cpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -DNETCAT_STANDALONE -fsanitize=address,undefined -fno-pie -no-pie "$<" -o "$@"

.PHONY: test-network-tcp-receive-pool
test: test-network-tcp-receive-pool
test-network-tcp-receive-pool: $(BUILD_DIR)/tests/network_tcp_receive_pool_test
	$<
$(BUILD_DIR)/tests/network_tcp_receive_pool_test: tests/network_tcp_receive_pool_test.cpp $(wildcard userspace/services/network/tcp/*.hpp) userspace/services/network/internet/wire.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -pthread -I. -fsanitize=address,undefined -fno-pie -no-pie "$<" -o "$@"

.PHONY: test-network-tcp-receive-pool-tsan
test-network-tcp-receive-pool-tsan:
	@mkdir -p "$(BUILD_DIR)/tests"
	$(HOST_CXX) -std=c++20 -O1 -g -Wall -Wextra -Werror -pthread -I. -fsanitize=thread -fno-pie -no-pie tests/network_tcp_receive_pool_test.cpp -o "$(BUILD_DIR)/tests/network_tcp_receive_pool_tsan"
	"$(BUILD_DIR)/tests/network_tcp_receive_pool_tsan"

.PHONY: test-network-tcp-autotune
test: test-network-tcp-autotune
test-network-tcp-autotune: $(BUILD_DIR)/tests/network_tcp_autotune_test
	$<
$(BUILD_DIR)/tests/network_tcp_autotune_test: tests/network_tcp_autotune_test.cpp userspace/services/network/tcp/receive_autotune.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -I. -fsanitize=address,undefined -fno-pie -no-pie "$<" -o "$@"

.PHONY: test-network-work-schedule
test: test-network-work-schedule
test-network-work-schedule: $(BUILD_DIR)/tests/network_work_schedule_test
	$<
$(BUILD_DIR)/tests/network_work_schedule_test: tests/network_work_schedule_test.cpp userspace/services/network/runtime/work_schedule.hpp userspace/services/network/configuration/tuning_file.hpp include/tunix/sysctl.h
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -I. -Iinclude -fsanitize=address,undefined -fno-pie -no-pie "$<" -o "$@"

.PHONY: test-network-tuning-tool
test: test-network-tuning-tool
test-network-tuning-tool: $(BUILD_DIR)/tests/network_tuning_tool_test
	$<
$(BUILD_DIR)/tests/network_tuning_tool_test: tests/network_tuning_tool_test.cpp userspace/tools/sysctl.cpp userspace/services/network/configuration/tuning_file.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -I. -Iinclude -fsanitize=address,undefined -fno-pie -no-pie "$<" -o "$@"

.PHONY: test-network-dns-wire
test: test-network-dns-wire
test-network-dns-wire: $(BUILD_DIR)/tests/network_dns_wire_test
	$<
$(BUILD_DIR)/tests/network_dns_wire_test: tests/network_dns_wire_test.cpp $(wildcard userspace/services/network/resolver/*.hpp)
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -I. -Iinclude -DNETWORK_HOST_TEST -fsanitize=address,undefined -fno-pie -no-pie "$<" -o "$@"

.PHONY: test-network-dns-transactions
test: test-network-dns-transactions
test-network-dns-transactions: $(BUILD_DIR)/tests/network_dns_transaction_test
	$<
$(BUILD_DIR)/tests/network_dns_transaction_test: tests/network_dns_transaction_test.cpp $(wildcard userspace/services/network/resolver/*.hpp) $(wildcard userspace/services/network/configuration/*.hpp)
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -I. -Iinclude -DNETWORK_HOST_TEST -fsanitize=address,undefined -fno-pie -no-pie "$<" -o "$@"

.PHONY: test-network-dns-peer
test: test-network-dns-peer
test-network-dns-peer: $(BUILD_DIR)/tests/network_dns_peer_client
	$(PYTHON) tests/network_dns_peer_test.py "$<"
$(BUILD_DIR)/tests/network_dns_peer_client: tests/network_dns_peer_client.cpp $(wildcard userspace/services/network/resolver/*.hpp)
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -I. -fsanitize=address,undefined -fno-pie -no-pie "$<" -o "$@"

.PHONY: test-network-dns-answers
test: test-network-dns-answers
test-network-dns-answers: $(BUILD_DIR)/tests/network_dns_answer_test
	$<
$(BUILD_DIR)/tests/network_dns_answer_test: tests/network_dns_answer_test.cpp $(wildcard userspace/services/network/resolver/*.hpp)
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -I. -Iinclude -DNETWORK_HOST_TEST -fsanitize=address,undefined -fno-pie -no-pie "$<" -o "$@"

.PHONY: test-network-dns-pending
test: test-network-dns-pending
test-network-dns-pending: $(BUILD_DIR)/tests/network_dns_pending_test
	$<
$(BUILD_DIR)/tests/network_dns_pending_test: tests/network_dns_pending_test.cpp $(wildcard userspace/services/network/resolver/*.hpp) userspace/services/owner_table.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -I. -Iinclude -DNETWORK_HOST_TEST -fsanitize=address,undefined -fno-pie -no-pie "$<" -o "$@"

.PHONY: test-network-dns-sockets
test: test-network-dns-sockets
test-network-dns-sockets: $(BUILD_DIR)/tests/network_dns_socket_test
	$<
$(BUILD_DIR)/tests/network_dns_socket_test: tests/network_dns_socket_test.cpp tests/support/network_dns_fixture.hpp $(wildcard userspace/services/network/resolver/*.hpp) $(wildcard userspace/services/network/udp/*.hpp) $(wildcard userspace/services/network/tcp/*.hpp) userspace/services/owner_table.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -I. -Iinclude -DNETWORK_HOST_TEST -fsanitize=address,undefined -fno-pie -no-pie "$<" -o "$@"

.PHONY: test-network-dns-owner
test: test-network-dns-owner
test-network-dns-owner: $(BUILD_DIR)/tests/network_dns_owner_test
	$<
$(BUILD_DIR)/tests/network_dns_owner_test: tests/network_dns_owner_test.cpp tests/support/network_dns_fixture.hpp $(wildcard userspace/services/network/resolver/*.hpp) $(wildcard userspace/services/network/udp/*.hpp) $(wildcard userspace/services/network/tcp/*.hpp) userspace/services/owner_table.hpp $(wildcard userspace/services/network/configuration/*.hpp)
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -I. -Iinclude -DNETWORK_HOST_TEST -fsanitize=address,undefined -fno-pie -no-pie "$<" -o "$@"

.PHONY: test-lto-toolchain
test: test-lto-toolchain
test-lto-toolchain:
	$(PYTHON) tests/lto_test.py

.PHONY: test-network-dns-service
test: test-network-dns-service
test-network-dns-service: $(BUILD_DIR)/tests/network_dns_service_test
	$<
$(BUILD_DIR)/tests/network_dns_service_test: tests/network_dns_service_test.cpp tests/support/network_dns_fixture.hpp include/tunix/resolver.h $(wildcard userspace/services/network/resolver/*.hpp) $(wildcard userspace/services/network/udp/*.hpp) $(wildcard userspace/services/network/tcp/*.hpp) userspace/services/owner_table.hpp $(wildcard userspace/services/network/configuration/*.hpp)
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -I. -Iinclude -DNETWORK_HOST_TEST -fsanitize=address,undefined -fno-pie -no-pie "$<" -pthread -o "$@"

.PHONY: test-netdb-lookup
test: test-netdb-lookup
test-netdb-lookup:
	@mkdir -p "$(BUILD_DIR)/tests"
	$(HOST_CXX) $(NETWORK_HOST_FLAGS) -no-pie -Dopen=tunix_test_open -Dclose=tunix_test_close -Dread=tunix_test_read tests/netdb_lookup_test.cpp userspace/libc/inet.cpp userspace/libc/netdb.cpp -o "$(BUILD_DIR)/tests/netdb_lookup_test"
	"$(BUILD_DIR)/tests/netdb_lookup_test"

.PHONY: test-network-dns-tool
test: test-network-dns-tool
DNS_TOOL_TESTS := $(addprefix $(BUILD_DIR)/tests/network_dns_tool_,test protected_test)
test-network-dns-tool: $(DNS_TOOL_TESTS)
	@set -e; for probe in $^; do "$$probe"; done
$(BUILD_DIR)/tests/network_dns_tool_protected_test: private DNS_TEST_FLAGS = -DTUNIX_DNS_SECURITY=1
$(DNS_TOOL_TESTS): tests/network_dns_tool_test.cpp userspace/tools/network_dns.cpp userspace/tools/network_inventory.hpp userspace/tools/network_replace.hpp $(wildcard userspace/services/network/configuration/*.hpp) $(wildcard userspace/services/network/resolver/*.hpp) include/tunix/resolver.h include/tunix/network_management.h include/tunix/dns_text.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) $(DNS_TEST_FLAGS) -std=c++20 -O2 -g -Wall -Wextra -Werror -I. -Iinclude -idirafter userspace/include -pthread -fsanitize=address,undefined -fno-pie -no-pie "$<" -o "$@"

.PHONY: test-network-dns-domains
test: test-network-dns-domains
test-network-dns-domains: $(BUILD_DIR)/tests/network_dns_domains_test
	$<
$(BUILD_DIR)/tests/network_dns_domains_test: tests/network_dns_domains_test.cpp userspace/services/network/resolver/domains.hpp userspace/services/network/resolver/name.hpp userspace/services/network/configuration/buffer.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -I. -Iinclude -DNETWORK_HOST_TEST -fsanitize=address,undefined -fno-pie -no-pie "$<" -o "$@"

.PHONY: test-network-dhcp4
test: test-network-dhcp4
test-network-dhcp4: $(BUILD_DIR)/tests/network_dhcp4_test
	$<
$(BUILD_DIR)/tests/network_dhcp4_test: tests/network_dhcp4_test.cpp $(wildcard userspace/services/network/autoconf/dhcp4_*.hpp) $(wildcard userspace/services/network/configuration/*.hpp) userspace/services/network/internet/wire.hpp userspace/services/network/internet/routes.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -I. -Iinclude -DNETWORK_HOST_TEST -fsanitize=address,undefined -fno-pie -no-pie "$<" -o "$@"

.PHONY: test-network-dhcp4-live test-network-dhcp4-live-uefi
test-network-dhcp4-live test-network-dhcp4-live-uefi: busybox-root-images
	$(PYTHON) tools/ahci_test.py --vendor "$(IOMMU_TEST_VENDOR)" --profile root --shell --shell-kind busybox --one-disk --nic --httpget --dhcp --httpget-capture \
	  $(if $(filter %-uefi,$@),--uefi --ovmf-code "$(OVMF_CODE)" --ovmf-vars "$(OVMF_VARS)") \
	  --executables "$(BUILD_DIR)/busybox-root/userspace" --disk "$(BUILD_DIR)/busybox-root/images/tunix$(if $(filter %-uefi,$@),-uefi).img" --output "$(BUILD_DIR)/busybox-root/dhcp-results"

.PHONY: test-network-dhcp4-expiry
test-network-dhcp4-expiry: busybox-root-images
	$(PYTHON) tools/ahci_test.py --vendor "$(IOMMU_TEST_VENDOR)" --profile root --shell --shell-kind busybox --one-disk --nic --dhcp-peer \
	  --executables "$(BUILD_DIR)/busybox-root/userspace" --disk "$(BUILD_DIR)/busybox-root/images/tunix.img" --output "$(BUILD_DIR)/busybox-root/dhcp-expiry-results"

.PHONY: test-network-ipv6
test: test-network-ipv6
test-network-ipv6: $(BUILD_DIR)/tests/network_ipv6_test
	$<
$(BUILD_DIR)/tests/network_ipv6_test: tests/network_ipv6_test.cpp $(wildcard userspace/services/network/ipv6/*.hpp) userspace/services/network/configuration/buffer.hpp userspace/services/network/internet/wire.hpp userspace/services/network/fragments.hpp userspace/services/network/neighbor_index.hpp userspace/services/network/path_mtu_cache.hpp userspace/services/network/byte_budget.hpp userspace/services/network/quote_history.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -I. -Iinclude -DNETWORK_HOST_TEST -fsanitize=address,undefined -fno-pie -no-pie "$<" -o "$@"

.PHONY: test-network-dhcp6
test: test-network-dhcp6
test-network-dhcp6: $(BUILD_DIR)/tests/network_dhcp6_test
	$<

$(BUILD_DIR)/tests/network_dhcp6_test: tests/network_dhcp6_test.cpp $(wildcard userspace/services/network/autoconf/dhcp6*.hpp) $(wildcard userspace/services/network/ipv6/*.hpp) $(wildcard userspace/services/network/configuration/*.hpp)
	@mkdir -p $(@D)
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -I. -Iinclude -DNETWORK_HOST_TEST -fsanitize=address,undefined -fno-pie -no-pie $< -o $@

.PHONY: test-network-ipv6-sockets
test: test-network-ipv6-sockets
test-network-ipv6-sockets: $(BUILD_DIR)/tests/network_ipv6_socket_test
	$<

$(BUILD_DIR)/tests/network_ipv6_socket_test: tests/network_ipv6_socket_test.cpp $(wildcard userspace/services/network/ipv6/*.hpp) userspace/services/network/configuration/buffer.hpp $(wildcard userspace/services/network/tcp/*.hpp) $(wildcard userspace/services/network/udp/*.hpp) userspace/services/network/ip_address.hpp include/tunix/network_socket.hpp userspace/services/network/socket_table.hpp userspace/services/owner_table.hpp
	@mkdir -p $(@D)
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -I. -Iinclude -fsanitize=address,undefined -fno-pie -no-pie $< -pthread -o $@

# The actual packed-store/codec implementation, with order-zero host allocation
# hooks and independent system liblz4 interoperability. No mock storage policy.
.PHONY: test-compression
test: test-compression
test-compression: $(BUILD_DIR)/tests/compression_test
	$(BUILD_DIR)/tests/compression_test

$(BUILD_DIR)/tests/compression_lz4.o: third_party/lz4/lz4.c third_party/lz4/lz4.h
	@mkdir -p "$(@D)"
	$(HOST_CC) -O2 -g $(LZ4_FLAGS) -fsanitize=address,undefined -fno-sanitize-recover=all -c "$<" -o "$@"

COMPRESSION_TEST_SOURCES := tests/compression_test.cpp kernel/mm/compressed_store.cpp \
  kernel/mm/compression.cpp kernel/arch/x86_64/page_pattern.S
$(BUILD_DIR)/tests/compression_test: $(COMPRESSION_TEST_SOURCES) kernel/include/kernel/compression.hpp \
  $(BUILD_DIR)/tests/compression_lz4.o
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -Ikernel/include -Ithird_party/lz4 \
	  -fsanitize=address,undefined -fno-sanitize-recover=all -pthread $(COMPRESSION_TEST_SOURCES) \
	  $(BUILD_DIR)/tests/compression_lz4.o -ldl -o "$@"

.PHONY: test-compression-tsan
test-compression-tsan:
	@mkdir -p "$(BUILD_DIR)/tests"
	$(HOST_CC) -O1 -g $(LZ4_FLAGS) -fsanitize=thread -c third_party/lz4/lz4.c -o "$(BUILD_DIR)/tests/compression_lz4_tsan.o"
	$(HOST_CXX) -std=c++20 -O1 -g -Wall -Wextra -Werror -Ikernel/include -Ithird_party/lz4 \
	  -fsanitize=thread -fno-pie -no-pie -pthread $(COMPRESSION_TEST_SOURCES) \
	  "$(BUILD_DIR)/tests/compression_lz4_tsan.o" -ldl -o "$(BUILD_DIR)/tests/compression_tsan"
	"$(BUILD_DIR)/tests/compression_tsan"

# Actual C-locale converter/storage, built with target public headers and host
# sanitizers. Kernel/descriptor/time and recursive FILE paths run in Tunix.
.PHONY: test-libc-wide
test: test-libc-wide
test-libc-wide: $(BUILD_DIR)/tests/libc_wide_test
	$<
$(BUILD_DIR)/tests/libc_wide_test: tests/libc_wide_test.c userspace/libc/wide.cpp userspace/libc/unicode_properties.hpp userspace/libc/unicode_ctype_data.inc userspace/include/wchar.h userspace/include/wctype.h userspace/include/math.h
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -ffreestanding -nostdinc \
	  -isystem "$(shell $(HOST_CC) -print-file-name=include)" -Iuserspace/include -Iinclude \
	  -fsanitize=address,undefined -c userspace/libc/wide.cpp -o "$(BUILD_DIR)/tests/libc_wide.o"
	$(PYTHON) tools/native-cc.py --build-dir "$(BUILD_DIR)" -fsanitize=address,undefined -c tests/libc_wide_test.c -o "$(BUILD_DIR)/tests/libc_wide_test.o"
	$(HOST_CXX) -fsanitize=address,undefined -Wl,--gc-sections "$(BUILD_DIR)/tests/libc_wide.o" "$(BUILD_DIR)/tests/libc_wide_test.o" -o "$@"

.PHONY: test-interval-timer
test: test-interval-timer
test-interval-timer: $(BUILD_DIR)/tests/interval_timer_test
	"$<"
$(BUILD_DIR)/tests/interval_timer_test: tests/interval_timer_test.cpp kernel/include/kernel/interval_timer_model.hpp include/tunix/abi.h
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-pie -no-pie -Ikernel/include -Iinclude "$<" -o "$@"

.PHONY: test-libc-modf
test: test-libc-modf
test-libc-modf: $(BUILD_DIR)/tests/libc_modf_test
	"$<"
$(BUILD_DIR)/tests/libc_modf.o: userspace/libc/upstream/musl/math/modf.c userspace/include/math.h
	@mkdir -p "$(@D)"
	$(HOST_CC) -std=c11 -O2 -g -Wall -Wextra -Werror -fno-builtin -ffreestanding -nostdinc \
	  -isystem "$(shell $(HOST_CC) -print-file-name=include)" -Iuserspace/include -Iinclude \
	  -Dmodf=tested_modf -fsanitize=address,undefined -c "$<" -o "$@"
$(BUILD_DIR)/tests/libc_modf_test: tests/libc_modf_test.cpp $(BUILD_DIR)/tests/libc_modf.o
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-pie -no-pie $^ -o "$@"

.PHONY: test-display-cells
test: test-display-cells
test-display-cells: $(BUILD_DIR)/tests/display_cells_test
	$<
$(BUILD_DIR)/tests/display_cells_test: tests/display_cells_test.cpp kernel/include/kernel/display_cells.hpp include/tunix/terminal_cursor.h
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -fsanitize=address,undefined \
	  -fno-sanitize-recover=all -Iinclude -Ikernel/include "$<" -o "$@"

.PHONY: test-pty-status test-pty test-pty-uefi
test: test-pty-status
test-pty-status: $(BUILD_DIR)/tests/pty_status_test
	"$<"
$(BUILD_DIR)/tests/pty_status_test: tests/pty_status_test.cpp userspace/services/terminal/pty_status.hpp include/tunix/pty_service.h
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -pthread -Iinclude -fsanitize=address,undefined -fno-pie -no-pie "$<" -o "$@"

test-pty: test-userspace

test-pty-uefi: check-qemu
	$(MAKE) disk-uefi check-gpr BUILD_DIR="$(BUILD_DIR)/userspace-test" BASH=0 SELF_TESTS=1
	$(PYTHON) tools/smoke.py --qemu "$(QEMU)" --disk "$(BUILD_DIR)/userspace-test/images/tunix-uefi.img" \
	  --accel "$(USER_TEST_ACCEL)" --cpu "$(USER_TEST_CPU)" --cpus "$(USER_TEST_CPUS)" --memory "$(QEMU_MEMORY)" --timeout 120 \
	  $(if $(filter 1,$(USER_TEST_CPU_PM)),--cpu-pm) \
	  --uefi --ovmf-code "$(OVMF_CODE)" --ovmf-vars "$(OVMF_VARS)" --expect 'keytest: ready>' \
	  --require 'pty: allocation, line discipline, raw I/O, rights and forkpty passed' \
	  --require 'pty: 320 live pairs, status page growth, tunable admission and retirement passed' \
	  --require 'tunix: userspace process and IRQ tests passed'

.PHONY: test-fstab test-mount-fs test-mount-fs-uefi
test: test-fstab
test-fstab: $(BUILD_DIR)/tests/fstab_test
	$<
$(BUILD_DIR)/tests/fstab_test: tests/fstab_test.cpp include/tunix/fstab.hpp include/tunix/mount_options.hpp include/tunix/mount.h
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-pie -no-pie -Iinclude "$<" -o "$@"
test-mount-fs test-mount-fs-uefi: root-test-images test-fstab
	PYTHONDONTWRITEBYTECODE=1 $(PYTHON) tools/ahci_test.py --vendor "$(IOMMU_TEST_VENDOR)" --profile root --root-fs "$(ROOT_FS)" --nic --mount-fs \
	  $(if $(filter %-uefi,$@),--uefi,) --ovmf-code "$(OVMF_CODE)" --ovmf-vars "$(OVMF_VARS)" \
	  --executables "$(BUILD_DIR)/root-test/userspace" --disk "$(BUILD_DIR)/root-test/images/tunix$(if $(filter %-uefi,$@),-uefi).img" --output "$(BUILD_DIR)/root-test/mount-results"

.PHONY: test-account-records
test-account-records: $(BUILD_DIR)/tests/account_records_test
	$<
$(BUILD_DIR)/tests/account_records_test: tests/account_records_test.cpp include/tunix/accounts/records.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -fsanitize=address,undefined -Iinclude "$<" -o "$@"
test: test-account-records

.PHONY: test-account-database
test-account-database: $(BUILD_DIR)/tests/account_database_test
	$<

$(BUILD_DIR)/tests/account_database_test: tests/account_database_test.cpp userspace/libc/account.cpp include/tunix/accounts/records.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -fsanitize=address,undefined -pthread -Iinclude "$<" -o "$@"

test: test-account-database

.PHONY: test-user-password
test-user-password: $(BUILD_DIR)/tests/user_password_test
	$<

$(BUILD_DIR)/tests/user_password_test: tests/user_password_test.cpp userspace/services/user/password.cpp userspace/services/user/password.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -fsanitize=address,undefined -pthread -Iinclude -isystem $(BUILD_DIR)/packages/libcrypt-dev/root/usr/include tests/user_password_test.cpp userspace/services/user/password.cpp -l:libcrypt.so.1 -o "$@"

.PHONY: test-user-database
test-user-database: $(BUILD_DIR)/tests/user_database_test
	$<

$(BUILD_DIR)/tests/user_database_test: tests/user_database_test.cpp userspace/services/user/database.cpp userspace/services/user/database.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -fsanitize=address,undefined -Iinclude tests/user_database_test.cpp userspace/services/user/database.cpp -o "$@"

test: test-user-database

.PHONY: test-user-store
test-user-store: $(BUILD_DIR)/tests/user_store_test
	$<

$(BUILD_DIR)/tests/user_store_test: tests/user_store_test.cpp userspace/services/user/home.cpp userspace/services/user/home.hpp userspace/services/user/store.cpp userspace/services/user/store.hpp userspace/services/user/database.cpp userspace/services/user/database.hpp include/tunix/accounts/records.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -fsanitize=address,undefined -Iinclude tests/user_store_test.cpp userspace/services/user/home.cpp userspace/services/user/store.cpp userspace/services/user/database.cpp -o "$@"

test: test-user-store

.PHONY: test-user-auth
test-user-auth: $(BUILD_DIR)/tests/user_auth_test $(BUILD_DIR)/tests/user_ssh_keys_test
	$<
	$(BUILD_DIR)/tests/user_ssh_keys_test

$(BUILD_DIR)/tests/user_ssh_keys_test: tests/user_ssh_keys_test.cpp userspace/services/user/ssh_keys.cpp userspace/services/user/auth.hpp kernel/crypto/sha256.cpp include/tunix/crypto/sha256.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -fsanitize=address,undefined -Iinclude $(filter %.cpp,$^) -o "$@"

$(BUILD_DIR)/tests/user_auth_test: tests/user_auth_test.cpp tests/settings_auth_test.cpp \
  userspace/services/user/settings.cpp userspace/services/user/settings.hpp userspace/services/user/protocol.hpp \
  include/tunix/internal/time_config.hpp include/tunix/system_settings.h \
  userspace/services/user/auth.cpp userspace/services/user/auth.hpp userspace/services/user/password.cpp userspace/services/user/password.hpp userspace/services/user/database.cpp userspace/services/user/database.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -fsanitize=address,undefined -Iinclude -isystem $(BUILD_DIR)/packages/libcrypt-dev/root/usr/include $(filter %.cpp,$^) -l:libcrypt.so.1 -o "$@"

.PHONY: user-test-images test-user-service test-user-service-uefi
user-test-images: check-qemu
	+$(MAKE) disk disk-uefi root-programs check-gpr BUILD_DIR="$(BUILD_DIR)/user-test" USER_TEST=1 ROOT_DISK=1 ROOT_BOOT_TEST=1 AHCI_BOOT=1 AHCI_TEST=0 IOMMU_BOOT=1 BUSYBOX=1 BASH=0 SELF_TESTS=0 SCHED_DEBUG=0

test-user-service test-user-service-uefi: user-test-images
	PYTHONDONTWRITEBYTECODE=1 $(PYTHON) tools/ahci_test.py --vendor "$(IOMMU_TEST_VENDOR)" --profile root --user-service --shell --shell-kind busybox --one-disk \
	  $(if $(filter %-uefi,$@),--uefi,) --ovmf-code "$(OVMF_CODE)" --ovmf-vars "$(OVMF_VARS)" \
	  --executables "$(BUILD_DIR)/user-test/userspace" --disk "$(BUILD_DIR)/user-test/images/tunix$(if $(filter %-uefi,$@),-uefi).img" --output "$(BUILD_DIR)/user-test/results$(if $(filter %-uefi,$@),-uefi)"

.PHONY: login-test-images test-login test-login-uefi test-account-exec test-account-exec-uefi account-test-images
login-test-images account-test-images: check-qemu
	+$(MAKE) disk disk-uefi root-programs check-gpr $(if $(filter account-test-images,$@),account-test-probe) BUILD_DIR="$(BUILD_DIR)/login-test" USER_TEST=0 ROOT_DISK=1 ROOT_BOOT_TEST=1 AHCI_BOOT=1 AHCI_TEST=0 IOMMU_BOOT=1 BUSYBOX=1 BASH=0 SELF_TESTS=0 SCHED_DEBUG=0

test-login test-login-uefi: login-test-images
test-account-exec test-account-exec-uefi: account-test-images
test-login test-login-uefi test-account-exec test-account-exec-uefi:
	PYTHONDONTWRITEBYTECODE=1 $(PYTHON) tools/ahci_test.py --vendor "$(IOMMU_TEST_VENDOR)" --profile root --login-fixture --shell --shell-kind busybox --one-disk $(if $(filter test-account-exec%,$@),--account-exec,) \
	  $(if $(filter %-uefi,$@),--uefi,) --ovmf-code "$(OVMF_CODE)" --ovmf-vars "$(OVMF_VARS)" \
	  --executables "$(BUILD_DIR)/login-test/userspace" --disk "$(BUILD_DIR)/login-test/images/tunix$(if $(filter %-uefi,$@),-uefi).img" --output "$(BUILD_DIR)/login-test/$(if $(filter test-account-exec%,$@),account,results)$(if $(filter %-uefi,$@),-uefi)"

.PHONY: test-user-config
test-user-config: $(BUILD_DIR)/tests/user_config_test
	$<
$(BUILD_DIR)/tests/user_config_test: tests/user_config_test.cpp userspace/services/user/sudo_cache.hpp include/tunix/account_exec.h userspace/services/user/config.cpp userspace/services/user/config.hpp userspace/services/user/rate_windows.hpp userspace/services/control_runtime.hpp include/tunix/internal/object_index.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-pie -no-pie -Iinclude $< userspace/services/user/config.cpp -o "$@"
test: test-user-config

.PHONY: test-user-home
test-user-home: $(BUILD_DIR)/tests/user_home_test
	$<
$(BUILD_DIR)/tests/user_home_test: tests/user_home_test.cpp userspace/services/user/home.cpp userspace/services/user/home.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-pie -no-pie $< userspace/services/user/home.cpp -o "$@"
test: test-user-home

.PHONY: test-storage-layout
test: test-storage-layout
test-storage-layout: $(BUILD_DIR)/tests/storage_layout_test
	$(PYTHON) tools/partition_fixture.py "$(BUILD_DIR)/tests/storage-layout-fixtures"
	$(BUILD_DIR)/tests/storage_layout_test "$(BUILD_DIR)/tests/storage-layout-fixtures"
STORAGE_LAYOUT_TEST_SOURCES := tests/storage_layout_test.cpp tests/hardware_heap.cpp \
  kernel/block/storage_layout.cpp kernel/block/partition.cpp kernel/crypto/sha256.cpp \
  kernel/crypto/fortuna.cpp kernel/crypto/chacha.cpp
$(BUILD_DIR)/tests/storage_layout_test: $(STORAGE_LAYOUT_TEST_SOURCES) kernel/crypto/chacha_core.hpp \
  kernel/include/kernel/fortuna.hpp tests/partition_fixture.hpp kernel/include/kernel/storage_layout.hpp \
  include/tunix/storage.h
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-pie -no-pie -Ikernel/include -Iinclude $(STORAGE_LAYOUT_TEST_SOURCES) -o "$@"

.PHONY: test-storage-broker-policy
test: test-storage-broker-policy
test-storage-broker-policy: $(BUILD_DIR)/tests/storage_broker_policy_test
	$(BUILD_DIR)/tests/storage_broker_policy_test
$(BUILD_DIR)/tests/storage_broker_policy_test: tests/storage_broker_policy_test.cpp userspace/services/storage/policy.cpp userspace/services/storage/policy.hpp userspace/services/storage/protocol.hpp include/tunix/storage_service.h include/tunix/storage.h userspace/services/storage/sources.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-pie -no-pie -Iinclude tests/storage_broker_policy_test.cpp userspace/services/storage/policy.cpp -o "$@"

INTERACTIVE_PROFILE ?= 1
INTERACTIVE_CPUS ?= 2
INTERACTIVE_BUILD ?= $(BUILD_DIR)/interactive$(if $(filter 0,$(INTERACTIVE_PROFILE)),-perf)
INTERACTIVE_PLACEMENT ?= 0
INTERACTIVE_DOWNLOAD ?= 0
INTERACTIVE_KEYS ?= 0
INTERACTIVE_RESULTS ?= $(INTERACTIVE_BUILD)/results
.PHONY: benchmark-interactive
benchmark-interactive: check-qemu
	+$(MAKE) disk sdk root-programs check-gpr BUILD_DIR="$(INTERACTIVE_BUILD)" SCHED_WAKE_PROFILE="$(INTERACTIVE_PROFILE)" KASLR=$(if $(filter 1,$(INTERACTIVE_PROFILE)),0,$(KASLR)) LTO_DEFAULT=$(if $(filter 0,$(INTERACTIVE_PROFILE)),1,0) USER_TEST=0 ROOT_DISK=1 ROOT_BOOT_TEST=1 AHCI_BOOT=1 AHCI_TEST=0 IOMMU_BOOT=1 BUSYBOX=1 BASH=0 SELF_TESTS=0 SCHED_DEBUG=0
	"$(INTERACTIVE_BUILD)/sdk/bin/x86_64-unknown-tunix-cc" -O2 -Wall -Wextra -Werror userspace/bench/interactive.c -o "$(INTERACTIVE_BUILD)/probe"
	$(PYTHON) tools/ahci_test.py --vendor "$(IOMMU_TEST_VENDOR)" --profile root --root-fs "$(ROOT_FS)" --shell --shell-kind busybox --one-disk \
	  $(if $(filter 1,$(INTERACTIVE_DOWNLOAD)),--nic --httpget --httpget-size-mib 64) $(if $(filter 0,$(INTERACTIVE_PROFILE)),--scheduler-no-trace) $(if $(filter 1,$(INTERACTIVE_PLACEMENT)),--scheduler-placement) $(if $(filter 1,$(INTERACTIVE_KEYS)),--scheduler-keys) --scheduler-probe "$(INTERACTIVE_BUILD)/probe" --disk "$(INTERACTIVE_BUILD)/images/tunix.img" \
	  --build-cpus "$(INTERACTIVE_CPUS)" --vcpu-pins "$(SERVICE_BENCH_VCPU_CPUS)" --helper-cpus "$(SERVICE_BENCH_HELPER_CPUS)" \
	  --executables "$(INTERACTIVE_BUILD)/userspace" --output "$(INTERACTIVE_RESULTS)"

.PHONY: test-sntp test-sntp-uefi
test-sntp test-sntp-uefi: busybox-root-images
	$(PYTHON) tools/ahci_test.py --vendor "$(IOMMU_TEST_VENDOR)" --profile root --shell --shell-kind busybox --one-disk --nic --sntp \
	  $(if $(filter %-uefi,$@),--uefi --ovmf-code "$(OVMF_CODE)" --ovmf-vars "$(OVMF_VARS)") \
	  --executables "$(BUILD_DIR)/busybox-root/userspace" --disk "$(BUILD_DIR)/busybox-root/images/tunix$(if $(filter %-uefi,$@),-uefi).img" \
	  --output "$(BUILD_DIR)/busybox-root/sntp-results"

.PHONY: test-unix-sockets test-unix-sockets-uefi
test-unix-sockets test-unix-sockets-uefi: busybox-root-images sdk
	"$(SDK_DIR)/bin/x86_64-unknown-tunix-cc" -Wall -Wextra -Werror -static \
	  tests/ports/unix-sockets/guest.c -o "$(BUILD_DIR)/busybox-root/unix-socket-probe"
	$(PYTHON) tools/ahci_test.py --vendor "$(IOMMU_TEST_VENDOR)" --transport "$(ROOT_TRANSPORT)" \
	  --profile root --shell --shell-kind busybox --one-disk \
	  $(if $(filter %-uefi,$@),--uefi --ovmf-code "$(OVMF_CODE)" --ovmf-vars "$(OVMF_VARS)") \
	  --unix-socket-probe "$(BUILD_DIR)/busybox-root/unix-socket-probe" \
	  $(if $(filter 1,$(UNIX_SOCKET_BENCHMARK)),--unix-socket-benchmark --vcpu-pins "$(SERVICE_BENCH_VCPU_CPUS)" --helper-cpus "$(SERVICE_BENCH_HELPER_CPUS)") \
	  --executables "$(BUILD_DIR)/busybox-root/userspace" \
	  --disk "$(BUILD_DIR)/busybox-root/images/tunix$(if $(filter %-uefi,$@),-uefi).img" \
	  --output "$(BUILD_DIR)/busybox-root/unix-socket-results"

.PHONY: test-dbus test-dbus-uefi test-dbus-tools benchmark-dbus dbus-benchmark-run
test: test-dbus-tools
test-dbus-tools:
	PYTHONDONTWRITEBYTECODE=1 $(PYTHON) tests/dbus_tools_test.py

benchmark-dbus: test-dbus-tools
	+$(MAKE) dbus-benchmark-run LTO_DEFAULT=1 SELF_TESTS=0 SCHED_DEBUG=0

dbus-benchmark-run: override DBUS_TEST_PORTS := dbus-probe
DBUS_TEST_PORTS := dbus-probe dbus-qt-probe dbus-user-session libglib2.0-0t64 udisks2 libudev1
test-dbus test-dbus-uefi dbus-benchmark-run: busybox-root-images sdk
	+GNU_PRODUCTS="$(abspath $(GNU_CROSS_DIR)/products)" $(PYTHON) tools/ports.py stage $(TPKG_SELECTION_FLAGS) \
	  $(foreach port,$(DBUS_TEST_PORTS),--port "$(port)") --build-dir "$(BUILD_DIR)/dbus" --sdk "$(SDK_DIR)"
	$(PYTHON) tests/dbus_elf_test.py "$(BUILD_DIR)/dbus/ports-root" $(if $(filter dbus-benchmark-run,$@),--transport-only)
	$(PYTHON) tools/dbus_fixture.py --build-dir "$(BUILD_DIR)" --vendor "$(IOMMU_TEST_VENDOR)" \
	  $(if $(filter dbus-benchmark-run,$@),--benchmark --vcpu-pins "$(SERVICE_BENCH_VCPU_CPUS)" --helper-cpus "$(SERVICE_BENCH_HELPER_CPUS)" $(if $(filter 1,$(DBUS_REVERSE)),--reverse) $(if $(filter 1,$(DBUS_SWEEP)),--sweep)) \
	  --packages "$(BUILD_DIR)/dbus/ports-root" --transport "$(ROOT_TRANSPORT)" $(if $(filter %-uefi,$@),--uefi)

.PHONY: test-usb-storage-uefi
test-usb-storage-uefi: check-qemu
	+$(MAKE) disk-uefi root-programs check-gpr BUILD_DIR="$(BUILD_DIR)/usb-storage" \
	  ROOT_DISK=1 ROOT_TRANSPORT=usb ROOT_PARTITION=2 \
	  UEFI_ROOT_SOURCE=PARTUUID=40bf87b9-746d-46e7-896a-3cd9e1cbaa29 \
	  ROOT_BOOT_TEST=1 BUSYBOX=1 BASH=0 SELF_TESTS=0 SCHED_DEBUG=0
	$(PYTHON) tools/usb_storage_test.py $(if $(USB_TEST_ROOT_SECTOR),--root-sector "$(USB_TEST_ROOT_SECTOR)") $(if $(USB_TEST_PEER_SECTOR),--peer-sector "$(USB_TEST_PEER_SECTOR)") --uefi --ovmf-code "$(OVMF_CODE)" --ovmf-vars "$(OVMF_VARS)" \
	  --vendor "$(IOMMU_TEST_VENDOR)" $(if $(filter 1,$(USB_TEST_HIGH_SPEED)),--high-speed) \
	  $(if $(USB_TEST_VCPU_PINS),--vcpu-pins "$(USB_TEST_VCPU_PINS)" --helper-cpus "$(USB_TEST_HELPER_CPUS)") \
	  --disk "$(BUILD_DIR)/usb-storage/images/tunix-uefi.img" --programs "$(BUILD_DIR)/usb-storage/userspace" \
	  --output "$(BUILD_DIR)/usb-storage/results-$(IOMMU_TEST_VENDOR)-$(if $(filter 1,$(USB_TEST_HIGH_SPEED)),high,super)$(if $(USB_TEST_PEER_SECTOR),-$(USB_TEST_PEER_SECTOR))$(if $(USB_TEST_ROOT_SECTOR),-root$(USB_TEST_ROOT_SECTOR))"

.PHONY: test-cpu-bitmap
test: test-cpu-bitmap
test-cpu-bitmap: $(BUILD_DIR)/tests/cpu_bitmap_test
	"$<"
$(BUILD_DIR)/tests/cpu_bitmap_test: tests/cpu_bitmap_test.cpp tests/hardware_heap.cpp kernel/include/kernel/cpu_bitmap.hpp kernel/include/kernel/owned_array.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -Wall -Wextra -Werror -fsanitize=address,undefined -pthread -Ikernel/include $(filter %.cpp,$^) -o "$@"

.PHONY: test-usb-bot-lun
test: test-usb-bot-lun
test-usb-bot-lun: $(BUILD_DIR)/tests/usb_bot_lun_test
	$<
$(BUILD_DIR)/tests/usb_bot_lun_test: tests/usb_bot_lun_test.cpp kernel/drivers/usb/core/mass_storage.cpp kernel/include/kernel/usb/mass_storage.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -Wall -Wextra -Werror -fsanitize=undefined,address \
	  $(filter -DTUNIX_TASK_%,$(CPPFLAGS)) -ffunction-sections -Wl,--gc-sections -Iinclude -Ikernel/include $(filter %.cpp,$^) -o "$@"

.PHONY: test-display-contract
test: test-display-contract
test-display-contract: $(BUILD_DIR)/tests/display_contract_test
	$<
$(BUILD_DIR)/tests/display_contract_test: tests/display_contract_test.cpp userspace/libc/display_selection.hpp include/tunix/display_selection.h include/tunix/display_layout.h include/tunix/display_inventory.h include/tunix/display_presentation.hpp data/driver-sdk/include/tunix/driver/display_pixels.hpp data/driver-sdk/include/tunix/driver/display_state.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -Wall -Wextra -Werror -I. -Iinclude "$<" -o "$@"

.PHONY: test-render-portability
test: test-render-portability
test-render-portability: $(BUILD_DIR)/tests/render_portability_test
	$<

$(BUILD_DIR)/tests/render_client.o: userspace/libc/render_client.c $(wildcard include/tunix/render*.h) userspace/include/tunix/ipc.h
	@mkdir -p "$(@D)"
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -Iinclude -idirafter userspace/include \
	  -Dgetsockopt=render_test_stamp -Dsend=render_test_bytes -Dsendmsg=render_test_send \
	  -Drecvmsg=render_test_receive -c "$<" -o "$@"

$(BUILD_DIR)/tests/render_portability_test: tests/render_portability_test.cpp $(BUILD_DIR)/tests/render_client.o \
    kernel/include/kernel/render_resources.hpp kernel/include/kernel/retained_display.hpp \
    kernel/include/kernel/service_policy.hpp kernel/include/kernel/pci_msix.hpp \
    include/tunix/display_surface.h $(wildcard include/tunix/render*.h) \
    include/tunix/internal/render_queue.hpp include/tunix/service_io.h \
    data/driver-sdk/include/tunix/driver/render_contract.hpp data/driver-sdk/include/tunix/driver/render_queue.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -Wall -Wextra -Werror -Iinclude -Ikernel/include -Idata/driver-sdk/include "$<" $(filter %.o,$^) -o "$@"

.PHONY: test-display-portability
test: test-display-portability
test-display-portability: $(BUILD_DIR)/tests/display_portability_test $(BUILD_DIR)/tests/pitched-display-drv
	$^

$(BUILD_DIR)/tests/pitched-display-drv: tests/driver-sdk/pitched-display.cpp data/driver-sdk/include/tunix/driver/display_state.hpp include/tunix/display_presentation.hpp include/tunix/display_layout.h include/tunix/display_metadata.h include/tunix/display_inventory.h
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -Wall -Wextra -Werror -Iinclude -Idata/driver-sdk/include "$<" -o "$@"

$(BUILD_DIR)/tests/display_portability_test: tests/display_portability_test.cpp \
		userspace/programs/desktop/native_topology.h userspace/programs/desktop/native_pacing.h \
		include/tunix/display_metadata.h userspace/libc/display_selection.hpp \
		include/tunix/display_selection.h include/tunix/display_layout.h include/tunix/display_inventory.h
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -Wall -Wextra -Werror -Iuserspace/libc -Iinclude -Iuserspace/programs/desktop "$<" -o "$@"

.PHONY: test-display-handoff
test: test-display-handoff
test-display-handoff: $(BUILD_DIR)/tests/display_policy_handoff_test
	$<
$(BUILD_DIR)/tests/display_policy_handoff_test: tests/display_policy_handoff_test.cpp userspace/services/display/policy/handoff.hpp kernel/proc/seat_offer.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -Wall -Wextra -Werror -I. -Iinclude "$<" -o "$@"

.PHONY: test-virtio-gpu-control
test: test-virtio-gpu-control
test-virtio-gpu-control: $(BUILD_DIR)/tests/virtio_gpu_control_test
	$<
$(BUILD_DIR)/tests/virtio_gpu_control_test: tests/virtio_gpu_control_test.cpp userspace/services/display/virtio/virgl_batch.hpp userspace/services/display/virtio/virgl_layout.hpp userspace/services/display/virtio/virgl_flights.hpp userspace/services/display/virtio/virgl_transfers.hpp userspace/services/display/virtio/virgl_state.hpp third_party/virgl/virgl_hw.h third_party/virgl/virgl_protocol.h third_party/virgl/formats.inc $(wildcard include/tunix/render*.h) include/tunix/virgl.h userspace/services/display/virtio/render_commands.hpp userspace/services/display/virtio/surface_arena.hpp userspace/services/display/virtio/presentation.hpp data/driver-sdk/include/tunix/driver/display_pixels.hpp userspace/services/display/virtio/resource.hpp userspace/services/display/virtio/control.hpp data/driver-sdk/include/tunix/driver/display_state.hpp userspace/services/display/virtio/geometry.hpp $(wildcard userspace/services/display/edid/*.hpp)
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -Wall -Wextra -Werror -I. -Iinclude "$<" -o "$@"

.PHONY: test-virtio-gpu-pixels
test-virtio-gpu-pixels: $(BUILD_DIR)/tests/virtio_gpu_pixel_commands
	python3 tools/virtio_gpu_pixels.py --qemu "$(QEMU)" "$<"

$(BUILD_DIR)/tests/virtio_gpu_pixel_commands: tests/virtio_gpu_pixel_commands.cpp userspace/services/display/virtio/resource.hpp kernel/include/kernel/virtio_gpu.hpp kernel/include/kernel/virtio_pci.hpp userspace/services/display/virtio/queue.hpp userspace/services/virtio/split_queue.hpp include/tunix/virtio_ring_layout.hpp userspace/services/display/virtio/control.hpp data/driver-sdk/include/tunix/driver/display_state.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -Wall -Wextra -Werror -I. -Ikernel/include -Iinclude "$<" -o "$@"

.PHONY: test-virtio-gpu-queue
test: test-virtio-gpu-queue
test-virtio-gpu-queue: $(BUILD_DIR)/tests/virtio_gpu_queue_test
	$<
$(BUILD_DIR)/tests/virtio_gpu_queue_test: tests/virtio_gpu_queue_test.cpp userspace/services/display/virtio/queue.hpp userspace/services/display/virtio/control.hpp data/driver-sdk/include/tunix/driver/display_state.hpp userspace/services/virtio/split_queue.hpp include/tunix/virtio_ring_layout.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-pie -no-pie -Wl,--wrap=malloc -I. -Iinclude "$<" -o "$@"

.PHONY: test-virtio-gpu-guest
ifeq ($(SELF_TESTS),1)
test-virtio-gpu-guest: kernel
endif
test-virtio-gpu-guest: check-qemu
	$(if $(filter 1,$(SELF_TESTS)),,$(error test-virtio-gpu-guest needs SELF_TESTS=1 for guest qualification))
	$(PYTHON) tools/make_uefi.py --kernel "$(BUILD_DIR)/kernel/tunix.elf" --output "$(BUILD_DIR)/images/virtio-gpu.img" --virtio-gpu
	$(PYTHON) tools/virtio_gpu_guest.py $(if $(filter 1,$(QEMU_VIRGL)),--virgl) --qemu "$(QEMU)" --image "$(BUILD_DIR)/images/virtio-gpu.img" --code "$(OVMF_CODE)" --vars "$(OVMF_VARS)" --vendor "$(IOMMU_TEST_VENDOR)"

.PHONY: test-virtio-gpu-production
test-virtio-gpu-production: check-qemu
	$(MAKE) kernel BUILD_DIR="$(BUILD_DIR)/gpu-production" SELF_TESTS=0 SCHED_DEBUG=0 GPU_SESSION_TEST=1
	$(PYTHON) tools/make_uefi.py --kernel "$(BUILD_DIR)/gpu-production/kernel/tunix.elf" --output "$(BUILD_DIR)/gpu-production/images/virtio-gpu.img" --virtio-gpu
	$(PYTHON) tools/virtio_gpu_guest.py $(if $(filter 1,$(QEMU_VIRGL)),--virgl) --production --qemu "$(QEMU)" --image "$(BUILD_DIR)/gpu-production/images/virtio-gpu.img" --code "$(OVMF_CODE)" --vars "$(OVMF_VARS)" --vendor "$(IOMMU_TEST_VENDOR)"

# Build the strike on the host; the renderer needs only the coverage masks.
FONT_PYTHON ?= /usr/bin/python3
$(BUILD_DIR)/fonts/fira-%.strike: third_party/fira-code/FiraCode-Regular.ttf tools/terminal_font.py
	@mkdir -p "$(@D)"
	$(FONT_PYTHON) tools/terminal_font.py "$<" "$*" "$@"

.PHONY: test-terminal-raster
test-terminal-raster: $(BUILD_DIR)/tests/terminal_raster_test $(BUILD_DIR)/fonts/fira-$(TERMINAL_FONT_SIZE).strike $(BUILD_DIR)/fonts/fira-24.strike
	$(foreach strike,$(filter %.strike,$^),"$<" "$(strike)" &&) true

$(BUILD_DIR)/tests/terminal_raster_test: tests/terminal_raster_test.cpp userspace/services/terminal/raster.hpp include/tunix/terminal_cell.h include/tunix/terminal_cursor.h
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -Wall -Wextra -Werror -I. -Iinclude "$<" -o "$@"

.PHONY: test-terminal-gpu
test-terminal-gpu: check-qemu
	+$(MAKE) kernel BUILD_DIR="$(BUILD_DIR)/gpu-console" SELF_TESTS=0 SCHED_DEBUG=0 GPU_CONSOLE_TEST=1
	$(PYTHON) tools/make_uefi.py --kernel "$(BUILD_DIR)/gpu-console/kernel/tunix.elf" --output "$(BUILD_DIR)/gpu-console/images/console.img" --virtio-gpu
	$(PYTHON) tools/terminal_gpu_test.py --qemu "$(QEMU)" --code "$(OVMF_CODE)" --vars "$(OVMF_VARS)" --image "$(BUILD_DIR)/gpu-console/images/console.img" --vendor "$(IOMMU_TEST_VENDOR)" --strike "$(BUILD_DIR)/gpu-console/fonts/fira-$(TERMINAL_FONT_SIZE).strike"

.PHONY: test-display-multiple-uefi
test-display-multiple-uefi: check-qemu
	+$(MAKE) kernel BUILD_DIR="$(BUILD_DIR)/gpu-console" SELF_TESTS=0 SCHED_DEBUG=0 GPU_CONSOLE_TEST=1
	$(PYTHON) tools/make_uefi.py --kernel "$(BUILD_DIR)/gpu-console/kernel/tunix.elf" --output "$(BUILD_DIR)/gpu-console/images/dual.img" --virtio-gpu
	$(PYTHON) tools/virtio_gpu_guest.py --two-gpus $(if $(DISPLAY_VFIO_GPU_SERVER),--remote-gpu-server "$(DISPLAY_VFIO_GPU_SERVER)") $(if $(filter 1,$(QEMU_VIRGL)),--virgl) --vendor "$(IOMMU_TEST_VENDOR)" --qemu "$(QEMU)" --code "$(OVMF_CODE)" --vars "$(OVMF_VARS)" --image "$(BUILD_DIR)/gpu-console/images/dual.img"

# Use a snapshot of an already populated demo root for the full-screen ports.
.PHONY: test-terminal-gpu-apps
test-terminal-gpu-apps: check-qemu
	+$(MAKE) kernel BUILD_DIR="$(DEMO_BUILD_DIR)" $(DEMO_BUILD_OPTIONS) GPU_CONSOLE_TEST=1
	$(PYTHON) tools/make_uefi.py --kernel "$(DEMO_BUILD_DIR)/kernel/tunix.elf" --output "$(DEMO_BUILD_DIR)/images/console-test.img" --virtio-gpu
	$(PYTHON) tools/terminal_gpu_test.py --qemu "$(QEMU)" --code "$(OVMF_CODE)" --vars "$(OVMF_VARS)" --image "$(DEMO_BUILD_DIR)/images/console-test.img" --vendor "$(IOMMU_TEST_VENDOR)" --strike "$(DEMO_BUILD_DIR)/fonts/fira-$(TERMINAL_FONT_SIZE).strike" --root "$(DEMO_ROOT_IMAGE)" --affinity-report "$(DEMO_BUILD_DIR)/console-$(IOMMU_TEST_VENDOR)-affinity.json"

# GTK feeds its window dimensions back to virtio, which headless QEMU cannot test.
DEMO_GPU_TEST = $(PYTHON) tools/terminal_gpu_test.py --production --display "$(QEMU_GPU_DISPLAY)" \
	  --qemu "$(QEMU)" --code "$(OVMF_CODE)" --vars "$(OVMF_VARS)" --root "$(DEMO_ROOT_IMAGE)" \
	  --vendor "$(QEMU_IOMMU_PROFILE)" --strike "$(DEMO_BUILD_DIR)/fonts/fira-$(TERMINAL_FONT_SIZE).strike"

.PHONY: test-demo-gpu-window test-demo-gpu-modes
test-demo-gpu-window: check-qemu
	$(DEMO_GPU_TEST) --image "$(DEMO_BUILD_DIR)/images/tunix-uefi.img"

test-demo-gpu-modes: check-qemu
	$(PYTHON) tools/make_uefi.py --kernel "$(DEMO_BUILD_DIR)/kernel/tunix.elf" \
	  --output "$(DEMO_BUILD_DIR)/images/console-720p.img" --virtio-gpu --gfxpayload 1280x720x32
	GDK_BACKEND=x11 $(DEMO_GPU_TEST) --modeset --check-gtk-window \
	  --image "$(DEMO_BUILD_DIR)/images/tunix-uefi.img"
	GDK_BACKEND=x11 $(DEMO_GPU_TEST) --modeset --check-gtk-window \
	  --image "$(DEMO_BUILD_DIR)/images/console-720p.img" --boot-size 1280x720

# Check the installed graphics packages against a writable native root.
.PHONY: test-mesa-egl test-render-provider test-virgl-cts test-virgl-pressure benchmark-virgl
MESA_TEST_VIRGL ?= 1
VIRGL_CTS_JOBS = $(or $(patsubst -j%,%,$(filter -j%,$(MAKEFLAGS))),1)
VIRGL_CTS_GROUPS ?= tests/virgl-cts/groups.txt
VIRGL_CTS_CACHE ?= $(BUILD_DIR)/virgl-cts-archives
MESA_TEST_DIR = $(BUILD_DIR)/mesa-test
test-render-provider: MESA_TEST_DIR = $(BUILD_DIR)/render-provider
test-render-provider: override MESA_TEST_VIRGL = 0
# Exercise a Mesa link with no device backend. The same endpoint also works
# with the shipping registry (override with PORTS_FEATURES=mesa.devices=on).
test-render-provider: PORTS_FEATURES ?= mesa.devices=off
mesa_uefi = $(or $(filter test-render-provider,$@),$(filter 1,$(MESA_TEST_VIRGL)))
# Exhaust one small test aperture without putting the host under memory pressure.
test-virgl-pressure: override QEMU_GPU_HOSTMEM = 8M
test-virgl-cts test-virgl-pressure benchmark-virgl: override MESA_TEST_VIRGL = 1
test-mesa-egl test-render-provider test-virgl-cts test-virgl-pressure benchmark-virgl: check-qemu
	+GNU_PRODUCTS="$(GNU_CROSS_DIR)/products" $(MAKE) disk $(if $(filter test-virgl-cts,$@),root-programs ports-stage,root-reset) \
	  BUILD_DIR="$(MESA_TEST_DIR)" ROOT_IMAGE="$(abspath $(MESA_TEST_DIR)/root.img)" ROOT_DISK=1 \
	  ROOT_TRANSPORT=ahci ROOT_SIZE_MB=512 ROOT_LOGIN_POLICY=autologin ROOT_BOOT_TEST=1 \
	  BUSYBOX=1 BASH=0 SELF_TESTS=0 SCHED_DEBUG=0 \
	  MESA_PRESENT_TEST=$(MESA_TEST_VIRGL) GPU_SESSION_TEST=$(MESA_TEST_VIRGL) \
	  $(if $(filter test-render-provider,$@),RENDER_REFERENCE_TEST=1 PORTS_FEATURES="$(PORTS_FEATURES)") \
	  PORTS="mesa-smoke$(if $(filter test-virgl-cts,$@), mesa-dev libstdc++-15-dev libm-dev zlib1g-dev)" \
	  $(if $(filter benchmark-virgl,$@),USER_LTO=1 KERNEL_LTO=1)
	$(if $(filter test-virgl-cts,$@),$(PYTHON) -B tools/virgl/cts.py "$(MESA_TEST_DIR)" \
	  --cache "$(VIRGL_CTS_CACHE)" --groups "$(VIRGL_CTS_GROUPS)" \
	  --gnu-prefix "$(GNU_PREFIX)" --jobs "$(VIRGL_CTS_JOBS)")
	$(if $(mesa_uefi),$(PYTHON) tools/make_uefi.py --kernel "$(MESA_TEST_DIR)/kernel/tunix.elf" \
	  --output "$(MESA_TEST_DIR)/images/tunix-uefi.img" --virtio-gpu)
	$(PYTHON) tools/ahci_test.py --profile root --shell --shell-kind busybox --one-disk \
	  $(if $(filter benchmark-virgl,$@),--sdk-benchmark --vcpu-pins "$(SERVICE_BENCH_VCPU_CPUS)" --helper-cpus "$(SERVICE_BENCH_HELPER_CPUS)",$(if $(filter test-virgl-pressure,$@),--sdk-pressure,--sdk-smoke)) \
	  --native-product $(if $(filter test-virgl-cts,$@),virgl-cts,mesa) \
	  $(if $(mesa_uefi),--uefi $(if $(filter test-render-provider,$@),--mesa-linear,--mesa-virgl)) --vendor "$(IOMMU_TEST_VENDOR)" \
	  --root-source "$(MESA_TEST_DIR)/root.img" --executables "$(MESA_TEST_DIR)/userspace" \
	  --disk "$(MESA_TEST_DIR)/images/$(if $(mesa_uefi),tunix-uefi.img,tunix.img)" \
	  --output "$(MESA_TEST_DIR)/$@-results"
	$(if $(filter benchmark-virgl,$@),$(PYTHON) -B tools/virgl/stats.py \
	  "$(MESA_TEST_DIR)/$@-results/uefi-$(IOMMU_TEST_VENDOR)-root-shell-one-disk.mesa.txt" $(VIRGL_REFERENCE))

# Boot the packaged Wire/Wayland event API tests on a disposable ext2 root.
.PHONY: test-wayland-wire
test-wayland-wire: check-qemu
	+$(MAKE) disk disk-uefi root-reset BUILD_DIR="$(BUILD_DIR)/wayland" ROOT_IMAGE="$(abspath $(BUILD_DIR)/wayland/root.img)" ROOT_DISK=1 ROOT_TRANSPORT=ahci ROOT_SIZE_MB=512 ROOT_LOGIN_POLICY=autologin ROOT_BOOT_TEST=1 BUSYBOX=1 BASH=0 SELF_TESTS=0 SCHED_DEBUG=0 PORTS=wayland-smoke
	$(PYTHON) tools/ahci_test.py --profile root --shell --shell-kind busybox --one-disk --sdk-smoke --native-product wayland-wire --uefi --vendor "$(IOMMU_TEST_VENDOR)" --root-source "$(BUILD_DIR)/wayland/root.img" --disk "$(BUILD_DIR)/wayland/images/tunix-uefi.img" --executables "$(BUILD_DIR)/wayland/userspace" --output "$(BUILD_DIR)/wayland/results"

.PHONY: test-wayland-scene test-wayland-output test-wayland-seat test-wayland-egl
test-wayland-scene: check-qemu
	+$(MAKE) disk disk-uefi root-reset BUILD_DIR="$(BUILD_DIR)/wayland" ROOT_IMAGE="$(abspath $(BUILD_DIR)/wayland/root.img)" ROOT_DISK=1 ROOT_TRANSPORT=ahci ROOT_SIZE_MB=512 ROOT_LOGIN_POLICY=autologin ROOT_BOOT_TEST=1 BUSYBOX=1 BASH=0 SELF_TESTS=0 SCHED_DEBUG=0 PORTS=wayland-scene-test
	$(PYTHON) tools/ahci_test.py --profile root --shell --shell-kind busybox --one-disk --sdk-smoke --native-product wayland-scene --uefi --vendor "$(IOMMU_TEST_VENDOR)" --root-source "$(BUILD_DIR)/wayland/root.img" --disk "$(BUILD_DIR)/wayland/images/tunix-uefi.img" --executables "$(BUILD_DIR)/wayland/userspace" --output "$(BUILD_DIR)/wayland/scene-results"

test-wayland-output: check-qemu
	+$(MAKE) disk root-reset BUILD_DIR="$(BUILD_DIR)/wayland" ROOT_IMAGE="$(abspath $(BUILD_DIR)/wayland/root.img)" ROOT_DISK=1 ROOT_TRANSPORT=ahci ROOT_SIZE_MB=512 ROOT_LOGIN_POLICY=autologin ROOT_BOOT_TEST=1 BUSYBOX=1 BASH=0 SELF_TESTS=0 SCHED_DEBUG=0 WAYLAND_OUTPUT_TEST=1 PORTS="wayland-scene-test wayland-smoke"
	$(PYTHON) tools/make_uefi.py --kernel "$(BUILD_DIR)/wayland/kernel/tunix.elf" --output "$(BUILD_DIR)/wayland/images/wayland-output.img" --virtio-gpu
	$(PYTHON) tools/ahci_test.py --profile root --shell --shell-kind busybox --one-disk --sdk-smoke --native-product wayland-wire --wayland-output --uefi --vendor "$(IOMMU_TEST_VENDOR)" --root-source "$(BUILD_DIR)/wayland/root.img" --disk "$(BUILD_DIR)/wayland/images/wayland-output.img" --executables "$(BUILD_DIR)/wayland/userspace" --output "$(BUILD_DIR)/wayland/output-results"

test-wayland-seat: check-qemu
	+$(MAKE) disk root-reset BUILD_DIR="$(BUILD_DIR)/wayland-seat" ROOT_IMAGE="$(abspath $(BUILD_DIR)/wayland-seat/root.img)" ROOT_DISK=1 ROOT_TRANSPORT=ahci ROOT_SIZE_MB=512 ROOT_LOGIN_POLICY=autologin ROOT_BOOT_TEST=1 BUSYBOX=1 BASH=0 SELF_TESTS=0 SCHED_DEBUG=0 USB_BOOT=1 WAYLAND_OUTPUT_TEST=3 PORTS="wayland-scene-test wayland-smoke"
	$(PYTHON) tools/make_uefi.py --kernel "$(BUILD_DIR)/wayland-seat/kernel/tunix.elf" --output "$(BUILD_DIR)/wayland-seat/images/wayland-seat.img" --virtio-gpu
	$(PYTHON) tools/ahci_test.py --profile root --shell --shell-kind busybox --one-disk --sdk-smoke --native-product wayland-wire --wayland-seat --uefi --vendor "$(IOMMU_TEST_VENDOR)" --root-source "$(BUILD_DIR)/wayland-seat/root.img" --disk "$(BUILD_DIR)/wayland-seat/images/wayland-seat.img" --executables "$(BUILD_DIR)/wayland-seat/userspace" --output "$(BUILD_DIR)/wayland-seat/output-results"

.PHONY: test-wayland-login test-wayland-greeter
WAYLAND_LOGIN_POLICY ?= firstboot
TVVT_TEST_APPS ?= 0
test-wayland-greeter: WAYLAND_LOGIN_POLICY=graphical
test-wayland-greeter: test-wayland-login
test-wayland-login: check-qemu test-display-handoff
	+GNU_PRODUCTS="$(abspath $(GNU_CROSS_DIR)/products)" $(MAKE) disk root-reset BUILD_DIR="$(BUILD_DIR)/wayland-login" ROOT_IMAGE="$(abspath $(BUILD_DIR)/wayland-login/root.img)" ROOT_DISK=1 ROOT_TRANSPORT=ahci ROOT_SIZE_MB=768 ROOT_LOGIN_POLICY=$(WAYLAND_LOGIN_POLICY) ROOT_TVVT_CONFIG=tests/tvvt-desktop/grid.conf ROOT_BOOT_TEST=1 BUSYBOX=1 BASH=0 SELF_TESTS=0 SCHED_DEBUG=0 USB_BOOT=1 PORTS="wayland-scene-test $(if $(filter 1,$(TVVT_TEST_APPS)),vim htop)"
ifeq ($(DISPLAY_DISK_ONLY_TEST),1)
	$(PYTHON) -c 'import subprocess, sys; table = subprocess.check_output(["nm", "--defined-only", sys.argv[1]]); assert b" tunix_gpu_start\n" not in table, "unexpected embedded GPU driver"' "$(BUILD_DIR)/wayland-login/kernel/tunix.elf"
endif
	$(PYTHON) tools/make_uefi.py --kernel "$(BUILD_DIR)/wayland-login/kernel/tunix.elf" --output "$(BUILD_DIR)/wayland-login/images/wayland-login.img" --virtio-gpu
	$(PYTHON) tools/ahci_test.py --profile root --shell --shell-kind busybox --one-disk --login-fixture --wayland-login $(if $(filter 1,$(DISPLAY_TEST_SECOND_GPU)),--wayland-second-gpu) $(if $(filter 1,$(DISPLAY_DISK_ONLY_TEST)),--wayland-disk-driver) $(if $(filter graphical,$(WAYLAND_LOGIN_POLICY)),--wayland-greeter $(if $(filter 1,$(TVVT_TEST_APPS)),--tvvt-apps)) --uefi --vendor "$(IOMMU_TEST_VENDOR)" --root-source "$(BUILD_DIR)/wayland-login/root.img" --disk "$(BUILD_DIR)/wayland-login/images/wayland-login.img" --executables "$(BUILD_DIR)/wayland-login/userspace" --output "$(BUILD_DIR)/wayland-login/results"

.PHONY: test-wlroots
test-wlroots: check-qemu
	+GNU_PRODUCTS="$(abspath $(GNU_CROSS_DIR)/products)" $(MAKE) disk disk-uefi root-reset BUILD_DIR="$(BUILD_DIR)/wlroots" ROOT_IMAGE="$(abspath $(BUILD_DIR)/wlroots/root.img)" ROOT_DISK=1 ROOT_TRANSPORT=ahci ROOT_SIZE_MB=512 ROOT_LOGIN_POLICY=autologin ROOT_BOOT_TEST=1 BUSYBOX=1 BASH=0 SELF_TESTS=0 SCHED_DEBUG=0 PORTS=wlroots-smoke
	$(PYTHON) tools/ahci_test.py --profile root --shell --shell-kind busybox --one-disk --sdk-smoke --native-product wlroots --uefi --vendor "$(IOMMU_TEST_VENDOR)" --root-source "$(BUILD_DIR)/wlroots/root.img" --disk "$(BUILD_DIR)/wlroots/images/tunix-uefi.img" --executables "$(BUILD_DIR)/wlroots/userspace" --output "$(BUILD_DIR)/wlroots/results"

.PHONY: test-xwayland
test-xwayland: check-qemu
	+GNU_PRODUCTS="$(abspath $(GNU_CROSS_DIR)/products)" $(MAKE) disk-uefi root-reset \
	  BUILD_DIR="$(BUILD_DIR)/xwayland" ROOT_IMAGE="$(abspath $(BUILD_DIR)/xwayland/root.img)" \
	  ROOT_DISK=1 ROOT_TRANSPORT=ahci ROOT_SIZE_MB=768 ROOT_LOGIN_POLICY=autologin \
	  ROOT_BOOT_TEST=1 BUSYBOX=1 BASH=0 SELF_TESTS=0 SCHED_DEBUG=0 PORTS=xwayland-smoke
	$(PYTHON) tools/ahci_test.py --profile root --shell --shell-kind busybox --one-disk \
	  --sdk-smoke --native-product xwayland --uefi --vendor "$(IOMMU_TEST_VENDOR)" \
	  --root-source "$(BUILD_DIR)/xwayland/root.img" --disk "$(BUILD_DIR)/xwayland/images/tunix-uefi.img" \
	  --executables "$(BUILD_DIR)/xwayland/userspace" --output "$(BUILD_DIR)/xwayland/results"

.PHONY: test-xwayland-desktop benchmark-xwayland
benchmark-xwayland: override TVVT_NATIVE_RENDERER = egl
test-xwayland-desktop benchmark-xwayland:
	+$(MAKE) test-tvvt-native TVVT_NATIVE_PANEL=quickshell LTO_DEFAULT=1 \
	  TVVT_NATIVE_RENDERER="$(TVVT_NATIVE_RENDERER)" \
	  TVVT_SUITE=$(if $(filter benchmark-%,$@),xwayland-benchmark,xwayland) \
	  TVVT_NATIVE_DIR="$(BUILD_DIR)/xwayland-$(TVVT_NATIVE_RENDERER)" TVVT_NATIVE_ROOT_SIZE_MB=1536 \
	  TVVT_NATIVE_EXTRA_PORTS="mesa-utils \
	    $(if $(filter benchmark-%,$@),xwayland-benchmark wayland-scene-test,xterm xprop xwayland-render-test) \
	    $(TVVT_NATIVE_EXTRA_PORTS)"

.PHONY: test-tvvt-desktop
test-tvvt-desktop: check-qemu
	+GNU_PRODUCTS="$(abspath $(GNU_CROSS_DIR)/products)" $(MAKE) disk-uefi root-reset BUILD_DIR="$(BUILD_DIR)/wlroots" ROOT_IMAGE="$(abspath $(BUILD_DIR)/wlroots/root.img)" ROOT_DISK=1 ROOT_TRANSPORT=ahci ROOT_SIZE_MB=512 ROOT_LOGIN_POLICY=autologin ROOT_BOOT_TEST=1 BUSYBOX=1 BASH=0 SELF_TESTS=0 SCHED_DEBUG=0 PORTS=tvvt-desktop-probe
	$(PYTHON) tools/ahci_test.py --profile root --shell --shell-kind busybox --one-disk --sdk-smoke --native-product tvvt-desktop --uefi --vendor "$(IOMMU_TEST_VENDOR)" --root-source "$(BUILD_DIR)/wlroots/root.img" --disk "$(BUILD_DIR)/wlroots/images/tunix-uefi.img" --executables "$(BUILD_DIR)/wlroots/userspace" --output "$(BUILD_DIR)/wlroots/desktop-results"

.PHONY: test-tvvt-upgrade
test-tvvt-upgrade: check-qemu
	@test -n "$(TVVT_UPGRADE_FROM)" || { echo "Set TVVT_UPGRADE_FROM to a directory of pre-WC archives"; exit 1; }
	+GNU_PRODUCTS="$(abspath $(GNU_CROSS_DIR)/products)" $(MAKE) disk-uefi ports-stage BUILD_DIR="$(BUILD_DIR)/wlroots" ROOT_IMAGE="$(abspath $(BUILD_DIR)/wlroots/upgrade.img)" ROOT_DISK=1 ROOT_TRANSPORT=ahci ROOT_SIZE_MB=512 ROOT_LOGIN_POLICY=autologin ROOT_BOOT_TEST=1 BUSYBOX=1 BASH=0 SELF_TESTS=0 SCHED_DEBUG=0 PORTS="tvvt-desktop-probe tpkg"
	$(PYTHON) tools/tvvt_upgrade.py "$(BUILD_DIR)/wlroots" "$(TVVT_UPGRADE_FROM)"
	$(PYTHON) tools/ahci_test.py --profile root --shell --shell-kind busybox --one-disk --sdk-smoke --native-product tvvt-upgrade --uefi --vendor "$(IOMMU_TEST_VENDOR)" --root-source "$(BUILD_DIR)/wlroots/upgrade.img" --disk "$(BUILD_DIR)/wlroots/images/tunix-uefi.img" --executables "$(BUILD_DIR)/wlroots/userspace" --output "$(BUILD_DIR)/wlroots/upgrade-results"

TVVT_NATIVE_RENDERER ?= pixman
TVVT_NATIVE_PANEL ?= quickshell
TVVT_NATIVE_LATENCY ?= 0
TVVT_PANEL_PROFILE ?= 0
TVVT_INTERACTIVE_SAMPLES ?= 0
TVVT_W9_LOADS ?=
TVVT_W9_TRACE ?= 0
TVVT_KEY_FLUSH ?= 0
TVVT_KEY_POINTER ?= 0
TVVT_SYNC_PRESENT ?= 0
TVVT_W9_TUNING ?=
TVVT_W9_ANIMATION ?= 0
TVVT_W9_SCALE ?= 100
TVVT_W9_SIZE ?=
TVVT_FORCE_COMPOSE ?= 0
TVVT_KEY_PATTERN ?=
TVVT_KEY_SEED ?= 1
TVVT_NATIVE_DIR := $(BUILD_DIR)/tvvt-native
TVVT_NATIVE_ROOT_SIZE_MB ?= $(if $(strip $(TVVT_GEANY)$(TVVT_DOOM)),2048,$(if $(filter quickshell,$(TVVT_NATIVE_PANEL)),1024,512))
TVVT_NATIVE_RESULTS ?= $(TVVT_NATIVE_DIR)/$(TVVT_NATIVE_RENDERER)-$(if $(filter 1,$(TVVT_NATIVE_LATENCY)),latency,$(TVVT_NATIVE_PANEL))-results
# Tuning writes require root. Geany keeps the first-boot login exercise when
# running without overrides.
TVVT_NATIVE_LOGIN = $(if $(TVVT_W9_LOADS),$(if $(TVVT_W9_TUNING),demo,$(if $(TVVT_GEANY),firstboot,demo)),firstboot)
.PHONY: tvvt-native-images test-tvvt-native benchmark-tvvt-interactive benchmark-wayland-w9 benchmark-wayland-keys
TVVT_GAME_HZ ?= 60
TVVT_GAME_DELAY ?= 0
.PHONY: benchmark-desktop-game
benchmark-desktop-game:
	+$(MAKE) benchmark-tvvt-interactive TVVT_NATIVE_RENDERER=egl TVVT_W9_LOADS=idle \
	  TVVT_NATIVE_DIR="$(BUILD_DIR)/wayland-keys" TVVT_GAME="$(TVVT_GAME_HZ)" \
	  TVVT_INTERACTIVE_SAMPLES=$(or $(filter-out 0,$(TVVT_INTERACTIVE_SAMPLES)),128) \
	  TVVT_NATIVE_RESULTS="$(if $(filter file,$(origin TVVT_NATIVE_RESULTS)),$(BUILD_DIR)/p0/game-results,$(TVVT_NATIVE_RESULTS))"

GEANY_LOAD ?= compile
.PHONY: benchmark-desktop-geany
benchmark-desktop-geany:
	+$(MAKE) benchmark-tvvt-interactive TVVT_NATIVE_RENDERER=egl TVVT_W9_LOADS=idle \
	  TVVT_NATIVE_DIR="$(BUILD_DIR)/wayland-keys" TVVT_GEANY="$(GEANY_LOAD)" \
	  TVVT_INTERACTIVE_SAMPLES=1 \
	  TVVT_NATIVE_RESULTS="$(if $(filter file,$(origin TVVT_NATIVE_RESULTS)),$(BUILD_DIR)/p1/geany-$(GEANY_LOAD),$(TVVT_NATIVE_RESULTS))"

DOOM_LOAD ?= cpu
.PHONY: benchmark-desktop-doom
benchmark-desktop-doom:
	+$(MAKE) benchmark-tvvt-interactive TVVT_NATIVE_RENDERER=egl TVVT_W9_LOADS="$(DOOM_LOAD)" \
	  TVVT_NATIVE_DIR="$(BUILD_DIR)/wayland-keys" TVVT_DOOM="$(DOOM_LOAD)" \
	  TVVT_INTERACTIVE_SAMPLES=$(or $(filter-out 0,$(TVVT_INTERACTIVE_SAMPLES)),24) \
	  TVVT_NATIVE_RESULTS="$(if $(filter file,$(origin TVVT_NATIVE_RESULTS)),$(BUILD_DIR)/p23/doom-$(DOOM_LOAD),$(TVVT_NATIVE_RESULTS))"

benchmark-wayland-keys:
	+$(MAKE) benchmark-wayland-w9 TVVT_NATIVE_DIR="$(if $(filter command line,$(origin TVVT_NATIVE_DIR)),$(TVVT_NATIVE_DIR),$(BUILD_DIR)/wayland-keys)" \
	  TVVT_KEY_PATTERN="$(or $(TVVT_KEY_PATTERN),paced)" \
	  TVVT_INTERACTIVE_SAMPLES=$(or $(filter-out 0,$(TVVT_INTERACTIVE_SAMPLES)),1024) \
	  TVVT_NATIVE_RESULTS="$(if $(filter file,$(origin TVVT_NATIVE_RESULTS)),$(BUILD_DIR)/wayland-keys/results,$(TVVT_NATIVE_RESULTS))"

# Separate recipes keep guests sequential even with a parallel outer make.
# Compare the uninstrumented RFB path and guest IRQ timestamps separately.
WC_BUILD_DIR ?= $(BUILD_DIR)/wc
WC_RESULTS ?= $(WC_BUILD_DIR)/run
.PHONY: test-tvvt-tools benchmark-tvvt-wc
test: test-tvvt-tools
test-tvvt-tools:
	PYTHONDONTWRITEBYTECODE=1 $(PYTHON) tests/tvvt_tools_test.py

.PHONY: test-tvvt-monitors
test: test-tvvt-monitors
test-tvvt-monitors:
	@mkdir -p "$(BUILD_DIR)/tests"
	$(HOST_CC) -D_GNU_SOURCE -std=c11 -Wall -Wextra -Werror -Iinclude -Iuserspace/programs/desktop \
	  -fsanitize=address,undefined -fno-sanitize-recover=all tests/tvvt_monitor_test.c \
	  userspace/programs/desktop/monitor_layout.c userspace/programs/desktop/monitor_store.c \
	  -o "$(BUILD_DIR)/tests/tvvt-monitors"
	cd "$(BUILD_DIR)/tests" && ./tvvt-monitors

# Layout transactions run against host Qt and an isolated XDG config directory.
# Prefer an explicit prefix when more than one Qt generator cache exists.
TVVT_HOST_QT ?= $(firstword $(wildcard $(or $(TPKG_CACHE_DIR),$(or $(XDG_CACHE_HOME),$(HOME)/.cache)/tunix/tpkg)/host-tools/qt-host/*/prefix))
.PHONY: test-tvvt-layout
test-tvvt-layout:
	cmake -S tests/tvvt-layout -B "$(BUILD_DIR)/layout-test" -G "Unix Makefiles" \
	  -DCMAKE_PREFIX_PATH="$(TVVT_HOST_QT)"
	+$(MAKE) -C "$(BUILD_DIR)/layout-test"
	cd "$(BUILD_DIR)/layout-test" && ./layout-test
	cd "$(BUILD_DIR)/layout-test" && ./arrangement-test

benchmark-tvvt-wc: test-tvvt-tools
	+$(MAKE) benchmark-wayland-w9 TVVT_NATIVE_DIR="$(WC_BUILD_DIR)/egl" \
	  TVVT_NATIVE_RESULTS="$(WC_RESULTS)-egl" TVVT_W9_LOADS="idle cpu" \
	  TVVT_W9_ANIMATION=120 TVVT_INTERACTIVE_SAMPLES=160
	+$(MAKE) benchmark-tvvt-interactive TVVT_NATIVE_DIR="$(WC_BUILD_DIR)/pixman" \
	  TVVT_NATIVE_RESULTS="$(WC_RESULTS)-pixman-latency" TVVT_W9_LOADS="idle cpu" \
	  TVVT_NATIVE_RENDERER=pixman TVVT_INTERACTIVE_SAMPLES=160
	+$(MAKE) test-tvvt-native LTO_DEFAULT=1 TVVT_NATIVE_DIR="$(WC_BUILD_DIR)/pixman" \
	  TVVT_NATIVE_RESULTS="$(WC_RESULTS)-pixman" TVVT_NATIVE_RENDERER=pixman \
	  TVVT_NATIVE_PANEL=quickshell TVVT_TEST_APPS=1
	+$(MAKE) benchmark-wayland-keys TVVT_NATIVE_DIR="$(WC_BUILD_DIR)/keys" \
	  TVVT_NATIVE_RESULTS="$(WC_RESULTS)-keys" TVVT_W9_LOADS="idle cpu" \
	  TVVT_INTERACTIVE_SAMPLES=512
	$(PYTHON) tools/tvvt_wc_report.py --pixman "$(WC_RESULTS)"

# Measure the selected panel, including its quiet interval before input.
# Keep result prefixes separate so repeated runs can be pooled by panel.
SHELL_RESULTS ?= $(BUILD_DIR)/tvvt-shell/run
SHELL_BUILD_DIR ?= $(BUILD_DIR)/tvvt-shell/guest
SHELL_SAMPLES ?= 160
SHELL_KEYS ?= 512
SHELL_IDLE_SECONDS ?= 4
SHELL_KEYS_ONLY ?= 0
.PHONY: benchmark-tvvt-shell benchmark-tvvt-panel
benchmark-tvvt-shell benchmark-tvvt-panel: TVVT_NATIVE_PANEL = quickshell
benchmark-tvvt-shell: test-tvvt-tools
	+$(MAKE) benchmark-tvvt-panel TVVT_NATIVE_PANEL="$(TVVT_NATIVE_PANEL)"
	$(PYTHON) tools/tvvt_wc_report.py $(if $(filter 1,$(SHELL_KEYS_ONLY)),--keys-only,--pixman) \
	  --panel "$(TVVT_NATIVE_PANEL)" "$(SHELL_RESULTS)-$(TVVT_NATIVE_PANEL)"

SHELL_NATIVE = TVVT_NATIVE_DIR="$(SHELL_BUILD_DIR)" TVVT_NATIVE_ROOT_SIZE_MB=1024 \
	TVVT_PANEL_PROFILE=1 TVVT_W9_LOADS="idle cpu" TVVT_NATIVE_PANEL="$(TVVT_NATIVE_PANEL)"
benchmark-tvvt-panel:
	@case "$(TVVT_NATIVE_PANEL)" in waybar|quickshell) ;; *) echo "Select TVVT_NATIVE_PANEL=waybar or quickshell"; exit 2;; esac
ifneq ($(SHELL_KEYS_ONLY),1)
	+$(MAKE) benchmark-wayland-w9 $(SHELL_NATIVE) TVVT_W9_ANIMATION=120 TVVT_INTERACTIVE_SAMPLES=$(SHELL_SAMPLES) \
	  TVVT_NATIVE_RESULTS="$(SHELL_RESULTS)-$(TVVT_NATIVE_PANEL)-egl"
	+$(MAKE) benchmark-tvvt-interactive $(SHELL_NATIVE) TVVT_NATIVE_RENDERER=pixman TVVT_INTERACTIVE_SAMPLES=$(SHELL_SAMPLES) \
	  TVVT_NATIVE_RESULTS="$(SHELL_RESULTS)-$(TVVT_NATIVE_PANEL)-pixman-latency"
endif
	+$(MAKE) benchmark-wayland-keys $(SHELL_NATIVE) TVVT_INTERACTIVE_SAMPLES=$(SHELL_KEYS) \
	  TVVT_NATIVE_RESULTS="$(SHELL_RESULTS)-$(TVVT_NATIVE_PANEL)-keys"

# Use identical workloads and one VM at a time. The comparison changes only
# wlroots' direct presentation eligibility, including in the fullscreen pass.
.PHONY: benchmark-tvvt-scanout
benchmark-tvvt-scanout:
	+$(MAKE) benchmark-wayland-w9 TVVT_NATIVE_DIR="$(WC_BUILD_DIR)/egl" \
	  TVVT_NATIVE_RESULTS="$(WC_RESULTS)-compose" TVVT_W9_LOADS=idle TVVT_FORCE_COMPOSE=1 \
	  TVVT_W9_ANIMATION=120 TVVT_INTERACTIVE_SAMPLES=64
	+$(MAKE) benchmark-wayland-w9 TVVT_NATIVE_DIR="$(WC_BUILD_DIR)/egl" \
	  TVVT_NATIVE_RESULTS="$(WC_RESULTS)-direct" TVVT_W9_LOADS=idle TVVT_FORCE_COMPOSE=0 \
	  TVVT_W9_ANIMATION=120 TVVT_INTERACTIVE_SAMPLES=64

benchmark-wayland-w9:
	+$(MAKE) benchmark-tvvt-interactive TVVT_NATIVE_RENDERER=egl \
	  TVVT_W9_LOADS="$(or $(TVVT_W9_LOADS),idle cpu io gpu)" \
	  TVVT_INTERACTIVE_SAMPLES=$(or $(filter-out 0,$(TVVT_INTERACTIVE_SAMPLES)),300) \
	  TVVT_NATIVE_RESULTS="$(if $(filter file,$(origin TVVT_NATIVE_RESULTS)),$(BUILD_DIR)/wayland-w9/results,$(TVVT_NATIVE_RESULTS))"

benchmark-tvvt-interactive:
	+$(MAKE) test-tvvt-native TVVT_NATIVE_PANEL=$(if $(filter waybar,$(TVVT_NATIVE_PANEL)),waybar,quickshell) \
	  TVVT_NATIVE_LATENCY=1 TVVT_INTERACTIVE_SAMPLES=$(if $(filter-out 0,$(TVVT_INTERACTIVE_SAMPLES)),$(TVVT_INTERACTIVE_SAMPLES),300) \
	  TVVT_NATIVE_RESULTS="$(if $(filter file,$(origin TVVT_NATIVE_RESULTS)),$(TVVT_NATIVE_DIR)/$(TVVT_NATIVE_RENDERER)-interactive-results,$(TVVT_NATIVE_RESULTS))" LTO_DEFAULT=1

tvvt-native-images: check-qemu
	+GNU_PRODUCTS="$(abspath $(GNU_CROSS_DIR)/products)" $(MAKE) disk root-reset \
	  BUILD_DIR="$(TVVT_NATIVE_DIR)" ROOT_IMAGE="$(abspath $(TVVT_NATIVE_DIR)/root.img)" \
	  ROOT_DISK=1 ROOT_TRANSPORT=ahci ROOT_SIZE_MB=$(TVVT_NATIVE_ROOT_SIZE_MB) ROOT_LOGIN_POLICY=$(TVVT_NATIVE_LOGIN) ROOT_BOOT_TEST=1 \
	  ROOT_TVVT_PANEL="$(filter waybar,$(TVVT_NATIVE_PANEL))" \
	  BUSYBOX=1 BASH=0 SELF_TESTS=0 SCHED_DEBUG=0 USB_BOOT=1 \
	  $(if $(strip $(TVVT_KEY_PATTERN)$(TVVT_GAME)$(TVVT_DOOM)$(filter 1,$(TVVT_PROFILE_TRACE))),SCHED_WAKE_PROFILE=1 KEY_LATENCY_PROFILE=1 KASLR=0) \
	  PORTS="tvvt-desktop-probe $(if $(TVVT_GEANY),geany-benchmark) $(if $(TVVT_DOOM),chocolate-doom) \
	    $(if $(filter glmark,$(TVVT_GEANY) $(TVVT_W9_LOADS)),glmark2-es2-wayland) \
	    $(if $(filter 1,$(TVVT_TEST_APPS)),htop) $(if $(filter egl,$(TVVT_NATIVE_RENDERER)),glfw-interop) \
	    $(if $(filter gtk,$(TVVT_NATIVE_PANEL)),tvvt-gtk-probe) \
	    $(if $(filter waybar,$(TVVT_NATIVE_PANEL)),waybar tunix-appearance) $(if $(filter quickshell,$(TVVT_NATIVE_PANEL)),tvvt-shell) \
	    $(if $(filter 1,$(TVVT_NATIVE_LATENCY)),wayland-scene-test) $(TVVT_NATIVE_EXTRA_PORTS)"
	$(PYTHON) tools/make_uefi.py --kernel "$(TVVT_NATIVE_DIR)/kernel/tunix.elf" \
	  --output "$(TVVT_NATIVE_DIR)/images/tvvt-native.img" --virtio-gpu

# The same event trace runs against Linux and a disposable Tunix disk. The
# guest also covers delegated paths, pressure, FAT32 unmount and both toolkits.
.PHONY: test-gvfs-linux
test-gvfs-linux: $(BUILD_DIR)/tests/eventfd-linux
	cd "$(BUILD_DIR)/tests" && ./eventfd-linux

INOTIFY_DIR ?= $(BUILD_DIR)/inotify/$(ROOT_FS)
.PHONY: test-inotify-linux test-inotify test-inotify-uefi benchmark-inotify-linux benchmark-inotify
test-inotify-linux: $(BUILD_DIR)/tests/inotify-linux
	cd "$(BUILD_DIR)/tests" && ./inotify-linux

benchmark-inotify-linux: $(BUILD_DIR)/tests/inotify-linux-bench
	cd "$(BUILD_DIR)/tests" && ./inotify-linux-bench

$(BUILD_DIR)/tests/eventfd-linux: tests/gvfs/events.c
$(BUILD_DIR)/tests/inotify-linux: tests/inotify/probe.c
$(BUILD_DIR)/tests/inotify-linux-bench: tests/inotify/bench.c
$(BUILD_DIR)/tests/inotify-linux $(BUILD_DIR)/tests/inotify-linux-bench $(BUILD_DIR)/tests/eventfd-linux:
	@mkdir -p "$(@D)"
	$(HOST_CC) -D_GNU_SOURCE -std=gnu11 -O2 -pthread -Wall -Wextra -Werror "$<" -o "$@"

test-inotify test-inotify-uefi benchmark-inotify: check-qemu
	+GNU_PRODUCTS="$(or $(GNU_PRODUCTS),$(abspath $(GNU_CROSS_DIR)/products))" $(MAKE) disk disk-uefi root-reset \
	  BUILD_DIR="$(INOTIFY_DIR)" ROOT_IMAGE="$(abspath $(INOTIFY_DIR)/root.img)" \
	  ROOT_DISK=1 ROOT_TRANSPORT=ahci ROOT_SIZE_MB=512 ROOT_LOGIN_POLICY=autologin ROOT_BOOT_TEST=1 \
	  BUSYBOX=1 BASH=0 SELF_TESTS=0 SCHED_DEBUG=0 LTO_DEFAULT=1 PORTS=inotify-probe
	$(PYTHON) tools/ahci_test.py --profile root --shell --shell-kind busybox --sdk-smoke \
	  --native-product inotify --vendor "$(IOMMU_TEST_VENDOR)" --memory-mib 8192 \
	  $(if $(filter benchmark-inotify,$@),--sdk-benchmark --one-disk --vcpu-pins "$(SERVICE_BENCH_VCPU_CPUS)" --helper-cpus "$(SERVICE_BENCH_HELPER_CPUS)") \
	  $(if $(filter %-uefi,$@),--uefi) --ovmf-code "$(OVMF_CODE)" --ovmf-vars "$(OVMF_VARS)" \
	  --root-source "$(INOTIFY_DIR)/root.img" --executables "$(INOTIFY_DIR)/userspace" \
	  --disk "$(INOTIFY_DIR)/images/tunix$(if $(filter %-uefi,$@),-uefi).img" \
	  --output "$(INOTIFY_DIR)/$@-$(IOMMU_TEST_VENDOR)"

FONT_TEST_DIR ?= $(BUILD_DIR)/font-packages/$(ROOT_FS)
.PHONY: test-fonts test-fonts-uefi
test-fonts test-fonts-uefi: check-qemu
	+$(MAKE) $(if $(filter %-uefi,$@),disk-uefi,disk) root-reset \
	  BUILD_DIR="$(FONT_TEST_DIR)" ROOT_IMAGE="$(abspath $(FONT_TEST_DIR)/root.img)" \
	  ROOT_DISK=1 ROOT_TRANSPORT=ahci ROOT_SIZE_MB=768 ROOT_LOGIN_POLICY=autologin ROOT_BOOT_TEST=1 \
	  BUSYBOX=1 BASH=0 SELF_TESTS=0 SCHED_DEBUG=0 LTO_DEFAULT=1 PORTS="fonts libfontconfig1"
	$(PYTHON) tools/ahci_test.py --profile root --shell --shell-kind busybox --sdk-smoke --one-disk \
	  --native-product fonts --vendor "$(IOMMU_TEST_VENDOR)" --memory-mib 8192 \
	  $(if $(filter %-uefi,$@),--uefi) --ovmf-code "$(OVMF_CODE)" --ovmf-vars "$(OVMF_VARS)" \
	  --root-source "$(FONT_TEST_DIR)/root.img" --executables "$(FONT_TEST_DIR)/userspace" \
	  --disk "$(FONT_TEST_DIR)/images/tunix$(if $(filter %-uefi,$@),-uefi).img" \
	  --output "$(FONT_TEST_DIR)/$@-$(IOMMU_TEST_VENDOR)"

GVFS_DIR ?= $(BUILD_DIR)/gvfs/$(ROOT_FS)
.PHONY: test-gvfs test-gvfs-uefi benchmark-gvfs
test-gvfs test-gvfs-uefi benchmark-gvfs: check-qemu
	+GNU_PRODUCTS="$(or $(GNU_PRODUCTS),$(abspath $(GNU_CROSS_DIR)/products))" $(MAKE) disk disk-uefi root-reset \
	  BUILD_DIR="$(GVFS_DIR)" ROOT_IMAGE="$(abspath $(GVFS_DIR)/root.img)" \
	  ROOT_DISK=1 ROOT_TRANSPORT=ahci ROOT_SIZE_MB=768 ROOT_LOGIN_POLICY=autologin ROOT_BOOT_TEST=1 \
	  BUSYBOX=1 BASH=0 SELF_TESTS=0 SCHED_DEBUG=0 LTO_DEFAULT=1 PORTS=gvfs-probe
	$(PYTHON) tests/gvfs_elf_test.py "$(GVFS_DIR)/ports-root"
	$(PYTHON) tools/ahci_test.py --profile root --shell --shell-kind busybox --sdk-smoke \
	  --native-product gvfs --vendor "$(IOMMU_TEST_VENDOR)" --memory-mib 8192 \
	  $(if $(filter benchmark-gvfs,$@),--sdk-benchmark --one-disk --vcpu-pins "$(SERVICE_BENCH_VCPU_CPUS)" --helper-cpus "$(SERVICE_BENCH_HELPER_CPUS)") \
	  $(if $(filter %-uefi,$@),--uefi) --ovmf-code "$(OVMF_CODE)" --ovmf-vars "$(OVMF_VARS)" \
	  --root-source "$(GVFS_DIR)/root.img" --executables "$(GVFS_DIR)/userspace" \
	  --disk "$(GVFS_DIR)/images/tunix$(if $(filter %-uefi,$@),-uefi).img" \
	  --output "$(GVFS_DIR)/$@-$(IOMMU_TEST_VENDOR)"

# Installed Qt applications run only in the guest, never as host probes.
QT6_RENDERER ?= egl
QT6_DIR ?= $(BUILD_DIR)/qt6/$(QT6_RENDERER)
.PHONY: test-qt6 test-quickshell
test-qt6 test-quickshell:
	@case "$(QT6_RENDERER)" in egl|pixman) ;; *) echo "Use QT6_RENDERER=egl or pixman"; exit 2;; esac
	+$(MAKE) tvvt-native-images LTO_DEFAULT=1 TVVT_NATIVE_DIR="$(QT6_DIR)" \
	  TVVT_NATIVE_LOGIN=autologin TVVT_NATIVE_RENDERER="$(QT6_RENDERER)" TVVT_NATIVE_PANEL=none \
	  TVVT_NATIVE_ROOT_SIZE_MB=1024 TVVT_NATIVE_EXTRA_PORTS=$(patsubst test-%,%,$@)-probe
	$(PYTHON) tests/qt6_elf_test.py "$(QT6_DIR)/ports-root" $(patsubst test-%,%,$@)
	$(PYTHON) tools/ahci_test.py --profile root --shell --shell-kind busybox --one-disk --sdk-smoke \
	  --native-product $(patsubst test-%,%,$@)$(if $(filter egl,$(QT6_RENDERER)),-egl) --uefi --vendor "$(IOMMU_TEST_VENDOR)" \
	  --root-source "$(QT6_DIR)/root.img" --disk "$(QT6_DIR)/images/tvvt-native.img" \
	  --executables "$(QT6_DIR)/userspace" --memory-mib 8192 \
	  --output "$(QT6_DIR)/$@-$(QT6_RENDERER)-$(IOMMU_TEST_VENDOR)"

.PHONY: test-supertuxkart
test-supertuxkart:
	+$(MAKE) test-tvvt-native LTO_DEFAULT=1 TVVT_SUITE=supertuxkart \
	  TVVT_NATIVE_DIR="$(BUILD_DIR)/supertuxkart-vm" TVVT_NATIVE_ROOT_SIZE_MB=3072 \
	  TVVT_NATIVE_RENDERER=egl TVVT_NATIVE_PANEL=quickshell \
	  TVVT_NATIVE_EXTRA_PORTS="supertuxkart $(TVVT_NATIVE_EXTRA_PORTS)"

.PHONY: test-tvvt-capture
test-tvvt-capture:
	+$(MAKE) test-tvvt-native TVVT_CAPTURE_TEST=1 TVVT_EXTENDED=1 TVVT_HOTPLUG=1 LTO_DEFAULT=1

.PHONY: test-tvvt-hotplug
test-tvvt-hotplug:
	+$(MAKE) test-tvvt-native TVVT_NATIVE_PANEL=$(if $(filter waybar,$(TVVT_NATIVE_PANEL)),waybar,quickshell) TVVT_HOTPLUG=1 TVVT_EXTENDED=1 LTO_DEFAULT=1

.PHONY: test-tvvt-guard
test-tvvt-guard:
	+$(MAKE) test-tvvt-native TVVT_NATIVE_PANEL=none TVVT_NATIVE_LOGIN=demo TVVT_GUARD_TEST=1 LTO_DEFAULT=1

.PHONY: test-dbus-desktop test-gvfs-desktop
test-gvfs-desktop: test-dbus-desktop
test-dbus-desktop:
	+$(MAKE) test-tvvt-native TVVT_NATIVE_PANEL=quickshell TVVT_BUS=1 \
	  TVVT_NATIVE_EXTRA_PORTS="dbus-desktop-probe $(TVVT_NATIVE_EXTRA_PORTS)"

# Gallium can create shader workers during the first overlay and widen
# their host affinity after QEMU placement. Reuse the desktop benchmark
# guard in QEMU only. Both placement snapshots must still match exactly.
$(BUILD_DIR)/tests/mesa-affinity-guard.so: tools/mesa_affinity_guard.c
	@mkdir -p "$(@D)"
	$(HOST_CC) -O2 -shared -fPIC "$<" -ldl -o "$@"

benchmark-virgl benchmark-virgl-linux benchmark-xwayland: $(BUILD_DIR)/tests/mesa-affinity-guard.so
benchmark-virgl benchmark-virgl-linux benchmark-xwayland: export TUNIX_TEST_MESA_AFFINITY_GUARD ?= $(abspath $(BUILD_DIR)/tests/mesa-affinity-guard.so)
.PHONY: virgl-linux-mesa benchmark-virgl-linux
# The two clients include the same workload and use the same CPU and LTO
# settings. Keep the guest OS and its native Mesa winsys as the variables.
VIRGL_REFERENCE_FLAGS = $(USER_ISA_FLAGS) -mtune=$(KERNEL_TUNE) -fcf-protection=return -fstack-clash-protection
virgl-linux-mesa:
	@$(PYTHON) -B tools/virgl/linux_mesa.py virgl --cflags="$(VIRGL_REFERENCE_FLAGS)" -j "$(VIRGL_CTS_JOBS)"

benchmark-virgl-linux: check-qemu
	@test -n "$(VIRGL_LINUX_KERNEL)" -a -n "$(VIRGL_LINUX_MODULES)" || { echo "Set VIRGL_LINUX_KERNEL and VIRGL_LINUX_MODULES"; exit 1; }
	BUILD_DIR="$(BUILD_DIR)" SERVICE_BENCH_VCPU_CPUS="$(SERVICE_BENCH_VCPU_CPUS)" \
	  SERVICE_BENCH_HELPER_CPUS="$(SERVICE_BENCH_HELPER_CPUS)" VIRGL_BENCHMARK=1 \
	  VIRGL_CLIENT_FLAGS="$(VIRGL_REFERENCE_FLAGS) $(LTO_FLAGS)" CC="$(HOST_CC)" \
	  bash tools/virgl_linux_reference.sh "$(VIRGL_LINUX_KERNEL)" "$(VIRGL_LINUX_MODULES)" "$(IOMMU_TEST_VENDOR)"

ifeq ($(TVVT_NATIVE_RENDERER),egl)
benchmark-file-manager benchmark-launcher benchmark-platform-tvvt: $(BUILD_DIR)/tests/mesa-affinity-guard.so
benchmark-file-manager benchmark-launcher benchmark-platform-tvvt: export TUNIX_TEST_MESA_AFFINITY_GUARD ?= $(abspath $(BUILD_DIR)/tests/mesa-affinity-guard.so)
endif

.PHONY: test-file-manager benchmark-file-manager
test-file-manager benchmark-file-manager:
	+$(MAKE) test-tvvt-native TVVT_NATIVE_PANEL=quickshell LTO_DEFAULT=1 \
	  TVVT_SUITE=$(if $(filter benchmark-%,$@),files-benchmark,files) \
	  TVVT_NATIVE_ROOT_SIZE_MB=$(if $(filter benchmark-%,$@),8192,2304) \
	  TVVT_NATIVE_DIR="$(if $(filter command line,$(origin TVVT_NATIVE_DIR)),$(TVVT_NATIVE_DIR),$(BUILD_DIR)/file-manager/$(TVVT_NATIVE_RENDERER))" \
	  TVVT_NATIVE_EXTRA_PORTS="file-manager-probe tar $(TVVT_NATIVE_EXTRA_PORTS)"

.PHONY: test-launcher benchmark-launcher
test-launcher benchmark-launcher:
	+$(MAKE) test-tvvt-native TVVT_NATIVE_PANEL=quickshell LTO_DEFAULT=1 \
	  TVVT_SUITE=$(if $(filter benchmark-%,$@),launcher-benchmark,launcher) \
	  TVVT_EXTENDED=$(if $(filter test-%,$@),1,0) TVVT_NATIVE_ROOT_SIZE_MB=2304 \
	  TVVT_NATIVE_DIR="$(if $(filter command line,$(origin TVVT_NATIVE_DIR)),$(TVVT_NATIVE_DIR),$(BUILD_DIR)/launcher/$(TVVT_NATIVE_RENDERER))" \
	  TVVT_NATIVE_EXTRA_PORTS="launcher-probe htop $(TVVT_NATIVE_EXTRA_PORTS)"

.PHONY: test-tvvt-display
test-tvvt-display:
	+$(MAKE) test-tvvt-native TVVT_NATIVE_PANEL=quickshell TVVT_SUITE=display LTO_DEFAULT=1 \
	  TVVT_EXTENDED=1 TVVT_NATIVE_ROOT_SIZE_MB=1536 \
	  TVVT_NATIVE_EXTRA_PORTS="xterm xprop xrandr $(TVVT_NATIVE_EXTRA_PORTS)"

.PHONY: test-settings-tvvt
test-settings-tvvt:
	+$(MAKE) test-tvvt-native TVVT_NATIVE_PANEL=quickshell LTO_DEFAULT=1 \
	  TVVT_SUITE=settings$(if $(filter demo,$(TVVT_NATIVE_LOGIN)),-demo) TVVT_NATIVE_ROOT_SIZE_MB=1536 \
	  TVVT_NATIVE_EXTRA_PORTS="runit mandoc tunix-manpages less texinfo qt6-probe tvvt-gtk-probe $(TVVT_NATIVE_EXTRA_PORTS)"

.PHONY: test-tvvt-editor
test-tvvt-editor:
	+$(MAKE) test-tvvt-native TVVT_NATIVE_PANEL=quickshell TVVT_SUITE=layout LTO_DEFAULT=1 \
	  TVVT_NATIVE_EXTRA_PORTS="tvvt-widget-examples $(TVVT_NATIVE_EXTRA_PORTS)"

.PHONY: test-account-tvvt
test-account-tvvt:
	+$(MAKE) test-tvvt-native TVVT_NATIVE_PANEL=quickshell TVVT_SUITE=accounts LTO_DEFAULT=1 \
	  TVVT_NATIVE_EXTRA_PORTS="zsh $(TVVT_NATIVE_EXTRA_PORTS)"

# Select the native compilation pins on the host with USERLAND_BENCH_VCPUS.
# The fixture uses one compiler per guest CPU and leaves placement to Tunix.
.PHONY: benchmark-platform-tvvt
benchmark-platform-tvvt:
	+$(MAKE) test-tvvt-native TVVT_NATIVE_PANEL=quickshell LTO_DEFAULT=1 \
	  TVVT_SUITE=platform-benchmark TVVT_NATIVE_ROOT_SIZE_MB=4096 \
	  TVVT_NATIVE_DIR="$(if $(filter command line,$(origin TVVT_NATIVE_DIR)),$(TVVT_NATIVE_DIR),$(BUILD_DIR)/platform-desktop/$(TVVT_NATIVE_RENDERER))" \
	  TVVT_NATIVE_EXTRA_PORTS="platform-probe $(TVVT_NATIVE_EXTRA_PORTS)"

test-tvvt-native: tvvt-native-images
	$(PYTHON) tools/ahci_test.py --profile root --shell --shell-kind busybox --one-disk --login-fixture \
	  --wayland-login $(if $(filter 1,$(TVVT_CAPTURE_TEST)),--tvvt-capture) $(if $(filter 1,$(TVVT_GUARD_TEST)),--tvvt-guard) $(if $(filter 1,$(TVVT_EXTENDED)),--tvvt-extended) $(if $(filter 1,$(TVVT_HOTPLUG)),--tvvt-hotplug) --tvvt-native "$(TVVT_NATIVE_RENDERER)" --tvvt-native-panel "$(TVVT_NATIVE_PANEL)" \
	  $(if $(filter 1,$(TVVT_TEST_APPS)),--tvvt-apps) $(if $(filter 1,$(TVVT_BUS)),--tvvt-bus) \
	  $(if $(filter platform-benchmark xwayland-benchmark,$(TVVT_SUITE)),--vcpu-pins "$(USERLAND_BENCH_VCPUS)" --helper-cpus "$(USERLAND_BENCH_HELPERS)" --memory-mib "$(PLATFORM_MEMORY_MIB)") \
	  $(if $(TVVT_SUITE),--tvvt-suite "$(TVVT_SUITE)") \
	  $(foreach load,$(TVVT_W9_LOADS),--tvvt-w9-load "$(load)") $(if $(filter 1,$(TVVT_W9_TRACE)),--tvvt-w9-trace) \
	  $(if $(filter 1,$(TVVT_FORCE_COMPOSE)),--tvvt-force-compose) \
	  $(if $(filter-out 0,$(TVVT_W9_ANIMATION)),--tvvt-w9-animation "$(TVVT_W9_ANIMATION)") \
	  $(if $(filter-out 100,$(TVVT_W9_SCALE)),--tvvt-w9-scale "$(TVVT_W9_SCALE)") \
	  $(if $(TVVT_W9_SIZE),--tvvt-w9-size "$(TVVT_W9_SIZE)") \
	  $(if $(TVVT_KEY_PATTERN),--tvvt-key-latency "$(TVVT_KEY_PATTERN)" --key-seed "$(TVVT_KEY_SEED)") $(if $(filter 1,$(TVVT_KEY_FLUSH)),--tvvt-key-flush) \
	  $(if $(filter 1,$(TVVT_KEY_POINTER)),--tvvt-key-pointer) \
	  $(if $(TVVT_GEANY),--tvvt-geany "$(TVVT_GEANY)") $(if $(filter 1,$(TVVT_PROFILE_TRACE)),--tvvt-profile-trace) \
	  $(if $(TVVT_DOOM),--tvvt-doom "$(TVVT_DOOM)") \
	  $(if $(TVVT_GAME),--tvvt-game "$(TVVT_GAME)" $(if $(filter 1,$(TVVT_GAME_DELAY)),--tvvt-game-delay)) \
	  $(foreach knob,$(TVVT_W9_TUNING),--sysctl "$(knob)") $(if $(filter 1,$(TVVT_SYNC_PRESENT)),--tvvt-sync-present) \
	  $(if $(filter-out 0,$(TVVT_INTERACTIVE_SAMPLES)),--tvvt-interactive-samples "$(TVVT_INTERACTIVE_SAMPLES)") \
	  $(if $(filter 1,$(TVVT_NATIVE_LATENCY)),--tvvt-native-latency) $(if $(filter 1,$(TVVT_PANEL_PROFILE)),--tvvt-panel-profile "$(SHELL_IDLE_SECONDS)") --uefi --vendor "$(IOMMU_TEST_VENDOR)" \
	  --root-source "$(TVVT_NATIVE_DIR)/root.img" --disk "$(TVVT_NATIVE_DIR)/images/tvvt-native.img" \
	  --executables "$(TVVT_NATIVE_DIR)/userspace" --output "$(TVVT_NATIVE_RESULTS)"
ifeq ($(TVVT_NATIVE_LATENCY)$(TVVT_KEY_PATTERN)$(TVVT_GAME)$(TVVT_GEANY)$(TVVT_DOOM),1)
ifeq ($(TVVT_INTERACTIVE_SAMPLES),0)
	$(PYTHON) tools/wayland_latency_summary.py "$(TVVT_NATIVE_RESULTS)/latency.jsonl"
else
	@set -e; for case in $(foreach app,gui terminal,$(addprefix $(app)-,$(or $(TVVT_W9_LOADS),idle loaded))); do \
	  printf '%s\n' "$$case"; \
	  $(PYTHON) tools/wayland_latency_summary.py "$(TVVT_NATIVE_RESULTS)/$$case.jsonl" \
	    --sample-count "$(TVVT_INTERACTIVE_SAMPLES)"; \
	done
endif
endif

test-wayland-egl: check-qemu
	+GNU_PRODUCTS="$(abspath $(GNU_CROSS_DIR)/products)" $(MAKE) disk root-reset BUILD_DIR="$(BUILD_DIR)/wayland-egl" ROOT_IMAGE="$(abspath $(BUILD_DIR)/wayland-egl/root.img)" ROOT_DISK=1 ROOT_TRANSPORT=ahci ROOT_SIZE_MB=512 ROOT_LOGIN_POLICY=autologin ROOT_BOOT_TEST=1 BUSYBOX=1 BASH=0 SELF_TESTS=0 SCHED_DEBUG=0 WAYLAND_OUTPUT_TEST=2 PORTS="wayland-scene-test wayland-smoke weston-simple-egl glfw-interop"
	$(PYTHON) tools/make_uefi.py --kernel "$(BUILD_DIR)/wayland-egl/kernel/tunix.elf" --output "$(BUILD_DIR)/wayland-egl/images/wayland-egl.img" --virtio-gpu
	$(PYTHON) tools/ahci_test.py --profile root --shell --shell-kind busybox --one-disk --sdk-smoke --native-product wayland-wire --wayland-egl --uefi --vendor "$(IOMMU_TEST_VENDOR)" --root-source "$(BUILD_DIR)/wayland-egl/root.img" --disk "$(BUILD_DIR)/wayland-egl/images/wayland-egl.img" --executables "$(BUILD_DIR)/wayland-egl/userspace" --output "$(BUILD_DIR)/wayland-egl/output-results"

.PHONY: test-wayland-w8
test-wayland-w8:
	+$(MAKE) test-wlroots
	+$(MAKE) test-wayland-egl
	+$(MAKE) test-wayland-login

WAYLAND_LATENCY_DIR := $(BUILD_DIR)/wayland-latency
WAYLAND_LATENCY_TRACE ?= 0
WAYLAND_LATENCY_RESULTS ?= $(WAYLAND_LATENCY_DIR)/$(if $(filter 1,$(WAYLAND_LATENCY_TRACE)),trace-results,output-results)

.PHONY: benchmark-wayland-interactive
benchmark-wayland-interactive: check-qemu
	+GNU_PRODUCTS="$(or $(GNU_PRODUCTS),$(GNU_CROSS_DIR)/products)" $(MAKE) disk root-reset \
	  BUILD_DIR="$(WAYLAND_LATENCY_DIR)" ROOT_IMAGE="$(abspath $(WAYLAND_LATENCY_DIR)/root.img)" \
	  ROOT_DISK=1 ROOT_TRANSPORT=ahci ROOT_SIZE_MB=512 ROOT_LOGIN_POLICY=autologin \
	  ROOT_BOOT_TEST=1 BUSYBOX=1 BASH=0 SELF_TESTS=0 SCHED_DEBUG=0 \
	  SCHED_WAKE_PROFILE=$(WAYLAND_LATENCY_TRACE) KASLR=$(if $(filter 1,$(WAYLAND_LATENCY_TRACE)),0,$(KASLR)) LTO_DEFAULT=1 WAYLAND_OUTPUT_TEST=4 \
	  PORTS="wayland-scene-test wayland-smoke $(if $(filter 1,$(WAYLAND_LATENCY_TRACE)),tunix-compositor-trace)"
	$(PYTHON) tools/make_uefi.py --kernel "$(WAYLAND_LATENCY_DIR)/kernel/tunix.elf" \
	  --output "$(WAYLAND_LATENCY_DIR)/images/wayland-latency.img" --virtio-gpu
	$(PYTHON) tools/ahci_test.py --profile root --shell --shell-kind busybox --one-disk --sdk-smoke \
	  --native-product wayland-wire --wayland-latency $(if $(filter 1,$(WAYLAND_LATENCY_TRACE)),--wayland-latency-trace) \
	  --uefi --vendor "$(IOMMU_TEST_VENDOR)" --root-source "$(WAYLAND_LATENCY_DIR)/root.img" \
	  --disk "$(WAYLAND_LATENCY_DIR)/images/wayland-latency.img" --executables "$(WAYLAND_LATENCY_DIR)/userspace" \
	  --output "$(WAYLAND_LATENCY_RESULTS)"
	$(PYTHON) tools/wayland_latency_summary.py "$(WAYLAND_LATENCY_RESULTS)/latency.jsonl" \
	  $(if $(filter 1,$(WAYLAND_LATENCY_TRACE)),--guest-frames "$(WAYLAND_LATENCY_RESULTS)/guest-frames.json")

.PHONY: test-fair-hierarchy
test: test-fair-hierarchy
test-fair-hierarchy: $(BUILD_DIR)/tests/fair_hierarchy_test
	"$<"

FAIR_HIERARCHY_TEST_SRC := tests/fair_hierarchy_test.cpp kernel/proc/fair_hierarchy.cpp \
  kernel/proc/fair_policy.cpp kernel/proc/fair_account.cpp kernel/proc/fair_ledger.cpp kernel/proc/fair_queue.cpp
$(BUILD_DIR)/tests/fair_hierarchy_test: $(FAIR_HIERARCHY_TEST_SRC) $(wildcard kernel/include/kernel/fair*.hpp) kernel/include/kernel/workload_path.hpp include/tunix/internal/object_index.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -fsanitize=address,undefined \
	  -fno-sanitize-recover=all -Ikernel/include -Iinclude $(FAIR_HIERARCHY_TEST_SRC) -o "$@"

# IG0 has no MMIO or device ownership dependencies.
.PHONY: test-intel-display-reference
test-intel-display-reference: test-iommu-survey
	$(PYTHON) tests/display/intel_reference_test.py

.PHONY: test-intel-modes
test-intel-modes: $(BUILD_DIR)/tests/intel_modes_test
	$< tests/display/ig0/linkr.edid tests/display/ig0/n100-general-definitions.bin

$(BUILD_DIR)/tests/intel_modes_test: tests/display/intel_modes_test.cpp kernel/drivers/display/intel_ddc.cpp \
    kernel/drivers/display/intel_ddc.hpp kernel/drivers/display/intel_clock.hpp \
    kernel/drivers/display/intel_watermark.hpp kernel/drivers/display/intel_gmbus.hpp include/tunix/intel_display.h \
    userspace/drivers/intel-gpu/connection.hpp $(wildcard userspace/services/display/edid/*.hpp)
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -ffunction-sections -fdata-sections \
	  -fsanitize=address,undefined -fno-sanitize-recover=all -Wl,--gc-sections -Ikernel/include -Iinclude \
	  $(filter %.cpp,$^) -o "$@"

.PHONY: test-ext4-crc test-ext4
test-ext4-crc: $(BUILD_DIR)/tests/ext4_crc_test
	"$<"
$(BUILD_DIR)/tests/ext4_crc_test: tests/ext4_crc_test.cpp $(BUILD_DIR)/tests/ext-fs/ext4_crc.o
	$(HOST_CXX) $(EXT_FS_FLAGS) -no-pie $^ -o "$@"

test-ext4: $(BUILD_DIR)/tests/ext4_test $(BUILD_DIR)/tests/ext4_placement_test test-ext4-crc
	"$(BUILD_DIR)/tests/ext4_placement_test"
	PYTHONDONTWRITEBYTECODE=1 $(PYTHON) tools/ext4_fixture.py "$(BUILD_DIR)/tests/ext4" --test "$<"

.PHONY: test-ext4-recovery
test-ext4-recovery: $(BUILD_DIR)/tests/ext4_test
	PYTHONDONTWRITEBYTECODE=1 $(PYTHON) tools/ext4_recovery.py "$(BUILD_DIR)/tests/ext4-recovery" --test "$<"

.PHONY: test-ext4-wide
test-ext4-wide: $(BUILD_DIR)/tests/ext4_wide_test
	PYTHONDONTWRITEBYTECODE=1 $(PYTHON) tools/ext4_wide_test.py "$(BUILD_DIR)/tests/ext4-wide" --test "$<"

.PHONY: test-ext4-ranges
test-ext4-ranges: $(BUILD_DIR)/tests/ext4_ranges_test
	PYTHONDONTWRITEBYTECODE=1 $(PYTHON) tools/ext4_ranges_test.py "$(BUILD_DIR)/tests/ext4-ranges" --test "$<"

.PHONY: test-ext4-directory
test-ext4-directory: $(BUILD_DIR)/tests/ext4_test
	@mkdir -p "$(BUILD_DIR)/tests/ext4"
	@set -eu; image="$(BUILD_DIR)/tests/ext4/subdirectories.raw"; \
	  rm -f "$$image"; truncate -s 160M "$$image"; \
	  mkfs.ext4 -qF -b 1024 -N 72000 -O fast_commit,large_dir -E lazy_itable_init=1 "$$image"; \
	  "$<" "$$image" directories; e2fsck -fn "$$image"

.PHONY: test-device-catalog
test: test-device-catalog
test-device-catalog: $(BUILD_DIR)/tests/device_catalog_test
	"$<" "$(BUILD_DIR)/tests"
$(BUILD_DIR)/tests/device_catalog_test: tests/device_catalog_test.cpp userspace/services/device/rules.cpp \
    userspace/services/device/rules.hpp kernel/include/kernel/device_catalog.hpp \
    kernel/include/kernel/device_names.hpp include/tunix/internal/device_names.hpp \
    include/tunix/device_manager.h include/tunix/hardware_info.h include/tunix/abi.h \
    kernel/include/kernel/object_index.hpp include/tunix/internal/object_index.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -Wall -Wextra -Werror -g -O1 -fsanitize=address,undefined \
	  -fno-sanitize-recover=all -fno-pie -no-pie -Ikernel/include -Iinclude \
	  -Wl,--wrap=fstat $(filter %.cpp,$^) -o "$@"

.PHONY: test-device-manager test-device-manager-uefi
test-device-manager test-device-manager-uefi: check-qemu test-device-catalog
	+$(MAKE) -f Makefile BUILD_DIR="$(BUILD_DIR)/device-manager" ROOT_DISK=1 ROOT_BOOT_TEST=1 \
	  USB_BOOT=1 BUSYBOX=1 BASH=0 SELF_TESTS=0 SCHED_DEBUG=0 \
	  $(if $(filter %-uefi,$@),disk-uefi,disk) root-programs check-gpr \
	  "$(BUILD_DIR)/device-manager/userspace/device-check.elf"
	$(PYTHON) tools/device_manager_test.py --build "$(BUILD_DIR)/device-manager" \
	  --qemu "$(QEMU)" --vendor "$(IOMMU_TEST_VENDOR)" \
	  $(if $(filter %-uefi,$@),--uefi --ovmf-code "$(OVMF_CODE)" --ovmf-vars "$(OVMF_VARS)")

include mk/userfs.mk

.PHONY: account-test-probe
account-test-probe: $(BUILD_DIR)/userspace/account-probe.elf
$(BUILD_DIR)/userspace/account-probe.elf: $(BUILD_DIR)/userspace/tests/account_exec.o $(BUILD_DIR)/userspace/services/user/client.o $(USER_COMMON)
	+$(USER_LD) -z shstk -pie --no-dynamic-linker -z now -z relro --gc-sections -o "$@" $(filter %.o,$^)
-include $(BUILD_DIR)/userspace/tests/account_exec.d
