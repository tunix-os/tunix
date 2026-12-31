# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

# 0: normal boot, 1: focused suite, 2: baseline workloads, 3: live-resize benchmark.
SHARED_RESIZE_TEST ?= 0
ifeq ($(filter $(SHARED_RESIZE_TEST),0 1 2 3),)
$(error SHARED_RESIZE_TEST must be 0, 1, 2 or 3)
endif
USER_ELFS := $(BUILD_DIR)/userspace/init.elf $(BUILD_DIR)/userspace/child.elf $(BUILD_DIR)/userspace/keytest.elf $(BUILD_DIR)/userspace/ld.so $(BUILD_DIR)/userspace/libtest.so
ifeq ($(BASH),1)
USER_ELFS += $(BUILD_DIR)/userspace/bash.elf
endif
USER_ELFS += $(BUILD_DIR)/userspace/intel-gpu-drv.elf $(BUILD_DIR)/userspace/virtio-gpu-drv.elf $(BUILD_DIR)/userspace/nic-info.elf $(BUILD_DIR)/userspace/service-demo.elf $(BUILD_DIR)/userspace/edu-drv.elf $(BUILD_DIR)/userspace/e1000e-drv.elf $(BUILD_DIR)/userspace/rtl8169-drv.elf $(BUILD_DIR)/userspace/virtio-net-drv.elf
USER_ELFS += $(addprefix $(BUILD_DIR)/userspace/,device-srv.elf devctl.elf libtunix-device.so.1)
USER_ELFS += $(BUILD_DIR)/userspace/libloader.so $(BUILD_DIR)/userspace/libtunix-observe.so
USER_ELFS += $(BUILD_DIR)/userspace/process.elf $(BUILD_DIR)/userspace/power.elf
USER_ELFS += $(BUILD_DIR)/userspace/login.elf $(BUILD_DIR)/userspace/user-srv.elf $(BUILD_DIR)/userspace/storage-srv.elf
USER_ELFS += $(addprefix $(BUILD_DIR)/userspace/,audio-srv.elf usb-audio-drv.elf hda-drv.elf virtio-snd-drv.elf audioctl.elf libtunix-audio.so.1)
USER_ELFS += $(BUILD_DIR)/userspace/stream-srv.elf $(BUILD_DIR)/userspace/network-srv.elf
USER_ELFS += $(BUILD_DIR)/userspace/compat-srv.elf $(BUILD_DIR)/userspace/compat-run.elf
USER_ELFS += $(BUILD_DIR)/userspace/terminal-srv.elf $(BUILD_DIR)/userspace/input-srv.elf $(BUILD_DIR)/userspace/display-srv.elf
ifeq ($(BUSYBOX),1)
USER_ELFS += $(BUILD_DIR)/userspace/busybox.elf
$(BUILD_DIR)/kernel/fs/vfs.o: $(BUILD_DIR)/generated/busybox_applets.inc
$(BUILD_DIR)/kernel/fs/vfs.o: CPPFLAGS += -I$(BUILD_DIR)/generated
endif
$(BUILD_DIR)/generated/busybox_applets.inc: ports/busybox/applets tools/busybox_manifest.py
	$(PYTHON) tools/busybox_manifest.py --header "$@"
# Keep native C/C++, libc, services and port wrappers on the same ISA policy.
# Hardware waits still use runtime qualification; these flags do not select them.
USER_ISA_FLAGS := -march=x86-64-v3 -maes -madx -mxsavec -mxsaves -mclflushopt \
  -mxsaveopt -mpclmul -msha -mclwb -mshstk
USER_FLAGS := -m64 $(USER_ISA_FLAGS) -mtune=$(KERNEL_TUNE) -ffreestanding -fPIE \
  -fno-stack-protector -fstack-clash-protection -fno-exceptions -fno-rtti -fno-threadsafe-statics -fno-use-cxa-atexit \
  -fcf-protection=return -std=c++20 -O2 -g -Wall -Wextra -Werror -ffunction-sections -fdata-sections
USER_FLAGS += $(if $(filter 1,$(USER_LTO_ENABLED)),$(LTO_FLAGS),-fno-lto)
# Shared libc is always a startup dependency. Its own TLS uses fixed offsets;
# runtime plugins retain global-dynamic TLS and the ordinary resolver path.
USER_FLAGS += $(if $(filter 1,$(USER_LIBC_PIC)),-fPIC -ftls-model=initial-exec)
# Bootstrap and runtime ISA dispatch retain machine-code boundaries.
$(addprefix $(BUILD_DIR)/userspace/,libc/early.o libc/memory.o libc/memory_bootstrap.o ldso/main.o): private USER_FLAGS += -fno-lto
USER_COMMON := $(addprefix $(BUILD_DIR)/userspace/libc/,config.o inet.o netdb.o netdb_legacy.o random.o spawn.o glob.o path_extra.o memory.o string_extra.o early.o) \
  $(BUILD_DIR)/userspace/libc/service_adapters.o $(BUILD_DIR)/userspace/libc/service_dispatch.o $(BUILD_DIR)/userspace/libc/stream_direct.o $(BUILD_DIR)/userspace/libc/socket_direct.o $(BUILD_DIR)/userspace/libc/unix_direct.o $(BUILD_DIR)/userspace/libc/loader.o $(BUILD_DIR)/userspace/libc/usage.o $(BUILD_DIR)/userspace/libc/terminal_direct.o $(BUILD_DIR)/userspace/libc/checked_copy.o $(BUILD_DIR)/userspace/libc/fast_clock.o $(BUILD_DIR)/userspace/libc/entry.o $(BUILD_DIR)/userspace/libc/syscalls.o \
  $(BUILD_DIR)/userspace/libc/directory.o $(BUILD_DIR)/userspace/libc/thread.o \
  $(BUILD_DIR)/userspace/libc/sync.o $(BUILD_DIR)/userspace/libc/wait.o \
  $(BUILD_DIR)/userspace/libc/wait_x86.o $(BUILD_DIR)/userspace/libc/ring.o $(BUILD_DIR)/userspace/libc/named_semaphore.o
ifeq ($(FORCE_FXSAVE),1)
USER_FLAGS += -mno-avx -mno-avx2
endif
# Reuse ISA/state/PIE policy while keeping C compilation free of host libc headers.
USER_CFLAGS = $(filter-out -std=c++20 -fno-exceptions -fno-rtti -fno-threadsafe-statics -fno-use-cxa-atexit,$(USER_FLAGS)) -std=c11
USER_STRING_SOURCES := $(wildcard userspace/libc/upstream/musl/string/*.c)
USER_STRING_SOURCES := $(filter-out $(addprefix userspace/libc/upstream/musl/string/,memcmp.c memchr.c strlen.c strnlen.c strcmp.c strncmp.c strchr.c strrchr.c),$(USER_STRING_SOURCES))
USER_STRING_OBJECTS := $(patsubst userspace/%.c,$(BUILD_DIR)/userspace/%.o,$(USER_STRING_SOURCES))
USER_ALLOC_SOURCES := $(wildcard userspace/libc/upstream/musl/mallocng/*.c)
USER_ALLOC_OBJECTS := $(patsubst userspace/%.c,$(BUILD_DIR)/userspace/%.o,$(USER_ALLOC_SOURCES))
USER_FORMAT_SOURCES := $(wildcard userspace/libc/upstream/musl/format/*.c)
USER_FORMAT_OBJECTS := $(patsubst userspace/%.c,$(BUILD_DIR)/userspace/%.o,$(USER_FORMAT_SOURCES))
USER_SCAN_SOURCES := $(wildcard userspace/libc/upstream/musl/scan/*.c)
USER_SCAN_OBJECTS := $(patsubst userspace/%.c,$(BUILD_DIR)/userspace/%.o,$(USER_SCAN_SOURCES))
USER_SORT_SOURCES := $(wildcard userspace/libc/upstream/musl/sort/*.c)
USER_SORT_OBJECTS := $(patsubst userspace/%.c,$(BUILD_DIR)/userspace/%.o,$(USER_SORT_SOURCES))
USER_TIME_SOURCES := $(wildcard userspace/libc/upstream/musl/time/*.c)
USER_COMMON += $(addprefix $(BUILD_DIR)/userspace/libc/,timezone.o timezone_data.o)
USER_COMMON += $(BUILD_DIR)/userspace/libc/sigevent.o $(BUILD_DIR)/userspace/libc/aio.o
USER_TIME_OBJECTS := $(patsubst userspace/%.c,$(BUILD_DIR)/userspace/%.o,$(USER_TIME_SOURCES))
USER_COMMON += $(patsubst userspace/%.c,$(BUILD_DIR)/userspace/%.o,$(wildcard userspace/libc/upstream/musl/pattern/*.c)) $(BUILD_DIR)/userspace/libc/port.o $(BUILD_DIR)/userspace/libc/auxiliary.o $(BUILD_DIR)/userspace/libc/acl.o $(BUILD_DIR)/userspace/libc/xattr.o $(USER_TIME_OBJECTS) $(BUILD_DIR)/userspace/libc/time.o $(BUILD_DIR)/userspace/libc/account.o $(BUILD_DIR)/userspace/libc/posix.o $(BUILD_DIR)/userspace/libc/pty.o $(BUILD_DIR)/userspace/libc/prng.o $(USER_SORT_OBJECTS) $(BUILD_DIR)/userspace/libc/jump.o $(USER_SCAN_OBJECTS) $(USER_FORMAT_OBJECTS) $(BUILD_DIR)/userspace/libc/environment.o $(BUILD_DIR)/userspace/libc/locale.o $(BUILD_DIR)/userspace/libc/convert.o $(BUILD_DIR)/userspace/libc/errors.o $(BUILD_DIR)/userspace/libc/format.o $(USER_STRING_OBJECTS) $(USER_ALLOC_OBJECTS) $(BUILD_DIR)/userspace/libc/allocate.o $(BUILD_DIR)/userspace/libc/stdio.o
USER_COMMON += $(BUILD_DIR)/userspace/libc/syscall_entry.o
USER_COMMON += $(BUILD_DIR)/userspace/libc/epoll.o
USER_COMMON += $(BUILD_DIR)/userspace/libc/display_client.o $(BUILD_DIR)/userspace/libc/render_client.o \
  $(BUILD_DIR)/userspace/libc/render_queue.o
# Compile the same provider discovery code for libc and the GNU-ABI bridge.
$(BUILD_DIR)/userspace/libc/render_client.o: userspace/libc/render_client.c $(BUILD_DIR)/userspace/flags mk/userspace.mk
	@mkdir -p "$(@D)"
	$(CC) $(USER_CFLAGS) -Iuserspace/include -Iinclude -MMD -MP -c "$<" -o "$@"
USER_MATH_OBJECTS := $(patsubst userspace/%.c,$(BUILD_DIR)/userspace/%.o,$(wildcard userspace/libc/upstream/musl/math/*.c))
USER_COMMON += $(USER_MATH_OBJECTS)
USER_COMMON += $(BUILD_DIR)/userspace/libc/storage_client.o $(BUILD_DIR)/userspace/libc/wide.o $(BUILD_DIR)/userspace/libc/port_extra.o
$(BUILD_DIR)/userspace/libc/upstream/musl/%.o: userspace/libc/upstream/musl/%.c $(BUILD_DIR)/userspace/flags mk/userspace.mk userspace/include/stdint.h
	@mkdir -p "$(@D)"
	$(CC) $(USER_CFLAGS) -Wno-parentheses -Wno-sign-compare -nostdinc -isystem "$(shell $(CC) -print-file-name=include)" \
	  -Iuserspace/include -Iinclude -include userspace/libc/upstream/musl/compat.h \
	  -MMD -MP -c "$<" -o "$@"
.PHONY: userspace force-user-flags
USER_SERVICE_OBJECTS := $(addprefix $(BUILD_DIR)/userspace/services/reference/,protocol.o state.o runtime.o client.o pool.o)
SERVICE_TEST_WAIT ?= auto
SERVICE_TEST_WAIT_MODES := auto park pause mwaitx waitpkg
ifeq ($(filter $(SERVICE_TEST_WAIT),$(SERVICE_TEST_WAIT_MODES)),)
$(error SERVICE_TEST_WAIT must be auto, park, pause, mwaitx or waitpkg)
endif
SERVICE_TEST_WAIT_auto := 0
SERVICE_TEST_WAIT_park := 1
SERVICE_TEST_WAIT_pause := 2
SERVICE_TEST_WAIT_mwaitx := 3
SERVICE_TEST_WAIT_waitpkg := 4
WORKLOAD_RUNTIME_TEST ?= 0
$(BUILD_DIR)/userspace/workload-runtime-flags: force-user-flags
	@mkdir -p "$(@D)"
	@printf '%s\n' '$(WORKLOAD_RUNTIME_TEST)' > "$@.tmp"
	@cmp -s "$@.tmp" "$@" || cp "$@.tmp" "$@"
$(BUILD_DIR)/userspace/tests/process_accounting.o: $(BUILD_DIR)/userspace/workload-runtime-flags
ifeq ($(RANDOM_UNSEEDED_TEST),1)
$(BUILD_DIR)/userspace/init/main.o: private USER_EXTRA_CPPFLAGS += -DTUNIX_RANDOM_UNSEEDED_TEST=1
endif
$(BUILD_DIR)/userspace/tests/vm.o: private USER_EXTRA_CPPFLAGS += -DTUNIX_USER_ASLR=$(USER_ASLR)
$(BUILD_DIR)/userspace/tests/process_accounting.o: private USER_EXTRA_CPPFLAGS += -DTUNIX_WORKLOAD_RUNTIME_TEST=$(WORKLOAD_RUNTIME_TEST)

$(BUILD_DIR)/userspace/service-test-flags: force-user-flags
	@mkdir -p "$(@D)"
	@printf '%s\n' '$(SERVICE_TEST_WAIT)' > "$@.tmp"
	@cmp -s "$@.tmp" "$@" || cp "$@.tmp" "$@"
$(BUILD_DIR)/userspace/tests/service_execution.o: $(BUILD_DIR)/userspace/service-test-flags
$(BUILD_DIR)/userspace/tests/service_execution.o: SERVICE_TEST_CPPFLAGS := -DTUNIX_SERVICE_TEST_WAIT=$(SERVICE_TEST_WAIT_$(SERVICE_TEST_WAIT))
-include $(USER_SERVICE_OBJECTS:.o=.d) $(BUILD_DIR)/userspace/tests/service_execution.d
ifneq ($(DIAGNOSTIC_BOOT),1)
$(BUILD_DIR)/userspace/init.elf: $(USER_SERVICE_OBJECTS) $(BUILD_DIR)/userspace/tests/service_execution.o
$(BUILD_DIR)/userspace/init.elf: $(BUILD_DIR)/userspace/tests/service_launch.o
$(BUILD_DIR)/userspace/init.elf: $(BUILD_DIR)/userspace/tests/service_device.o
ifeq ($(IOMMU_RETIRE_TEST),1)
$(BUILD_DIR)/userspace/init.elf: $(BUILD_DIR)/userspace/device/client.o
endif
$(BUILD_DIR)/userspace/init.elf: $(BUILD_DIR)/userspace/services/supervisor.o
endif
-include $(BUILD_DIR)/userspace/services/supervisor.d
-include $(BUILD_DIR)/userspace/tests/service_launch.d
-include $(BUILD_DIR)/userspace/tests/service_device.d
userspace: $(USER_ELFS)
$(BUILD_DIR)/userspace/flags: force-user-flags
	@mkdir -p "$(@D)"
	@printf '%s\n' '$(USER_FLAGS) USER_ASLR=$(USER_ASLR) RANDOM_UNSEEDED_TEST=$(RANDOM_UNSEEDED_TEST) DISPLAY_TEST_RETAIN_FRONT=$(DISPLAY_TEST_RETAIN_FRONT) GPU_SESSION_TEST=$(GPU_SESSION_TEST) RENDER_REFERENCE_TEST=$(RENDER_REFERENCE_TEST) WAYLAND_OUTPUT_TEST=$(WAYLAND_OUTPUT_TEST) MESA_PRESENT_TEST=$(MESA_PRESENT_TEST) GPU_CONSOLE_TEST=$(GPU_CONSOLE_TEST) SCHED_WAKE_PROFILE=$(SCHED_WAKE_PROFILE) KEY_LATENCY_PROFILE=$(KEY_LATENCY_PROFILE) USER_TEST=$(USER_TEST) SHARED_RESIZE_TEST=$(SHARED_RESIZE_TEST) STREAM_TEST=$(STREAM_TEST) DIAGNOSTIC_BOOT=$(DIAGNOSTIC_BOOT) COMPAT_TEST=$(COMPAT_TEST) LOG_TEST=$(LOG_TEST) LOG_DISK=$(LOG_DISK) USB_BOOT=$(USB_BOOT) USB_RUNTIME_TEST=$(USB_RUNTIME_TEST) PROCESS_INFO_TEST=$(PROCESS_INFO_TEST) POWER_TEST=$(POWER_TEST) ROOT_DISK=$(ROOT_DISK) ROOT_BOOT_TEST=$(ROOT_BOOT_TEST) FAT32_WRITE_TEST=$(FAT32_WRITE_TEST) PRIV_EXEC_TEST=$(PRIV_EXEC_TEST) EXT2_WRITE_TEST=$(EXT2_WRITE_TEST) DISK_EXEC_TEST=$(DISK_EXEC_TEST) EXT2_TEST=$(EXT2_TEST) FAT32_TEST=$(FAT32_TEST) N100_NIC_TEST=$(N100_NIC_TEST) NIC_BOOT_TEST=$(NIC_BOOT_TEST) NIC_MULTI_TEST=$(NIC_MULTI_TEST) NETWORK_OWNERS=$(NETWORK_OWNERS) NETWORK_BENCHMARK=$(NETWORK_BENCHMARK) NETWORK_DIRECT_SPINS=$(NETWORK_DIRECT_SPINS) NIC_QUEUE_ENTRIES=$(NIC_QUEUE_ENTRIES) NIC_BATCH=$(NIC_BATCH) NIC_SHARED_EVENTS=$(NIC_SHARED_EVENTS) NETWORK_CHECKSUM_AVX2=$(NETWORK_CHECKSUM_AVX2) NETWORK_BENCH_WAIT=$(NETWORK_BENCH_WAIT) NETWORK_BENCH_FAMILY=$(NETWORK_BENCH_FAMILY) NIC_LAB=$(NIC_LAB) IOMMU_QUEUE_TEST=$(IOMMU_QUEUE_TEST) IOMMU_RETIRE_TEST=$(IOMMU_RETIRE_TEST) IOMMU_USER_LAB=$(IOMMU_USER_LAB) BASH=$(BASH) BUSYBOX=$(BUSYBOX) SERVICE_DEMO=$(SERVICE_DEMO) SERVICE_BENCHMARK=$(SERVICE_BENCHMARK) SELF_TESTS=$(SELF_TESTS) PERF_TESTS=$(PERF_TESTS) IPC_BENCHMARK=$(IPC_BENCHMARK) TASK_SCALE_COUNT=$(TASK_SCALE_COUNT) TASK_SCALE_ROUNDS=$(TASK_SCALE_ROUNDS)' > "$@.tmp"
	@cmp -s "$@.tmp" "$@" || cp "$@.tmp" "$@"
$(BUILD_DIR)/userspace/%.o: userspace/%.cpp $(BUILD_DIR)/userspace/flags mk/userspace.mk userspace/include/stdint.h
	@mkdir -p "$(@D)"
	$(CXX) -Iuserspace/include -Iinclude -DTUNIX_SCHED_WAKE_PROFILE=$(SCHED_WAKE_PROFILE) -DTUNIX_KEY_LATENCY_PROFILE=$(KEY_LATENCY_PROFILE) -DTUNIX_SHARED_RESIZE_TEST=$(SHARED_RESIZE_TEST) -DTUNIX_STREAM_TEST=$(STREAM_TEST) -DTUNIX_COMPAT_TEST=$(COMPAT_TEST) -DTUNIX_LOG_TEST=$(LOG_TEST) -DTUNIX_LOG_DISK=$(LOG_DISK) -DTUNIX_PROCESS_INFO_TEST=$(PROCESS_INFO_TEST) -DTUNIX_POWER_TEST=$(POWER_TEST) -DTUNIX_USB_BOOT=$(USB_BOOT) -DTUNIX_USB_RUNTIME_TEST=$(USB_RUNTIME_TEST) -DTUNIX_ROOT_DISK=$(ROOT_DISK) -DTUNIX_ROOT_BOOT_TEST=$(ROOT_BOOT_TEST) -DTUNIX_USER_TEST=$(USER_TEST) -DTUNIX_FAT32_WRITE_TEST=$(FAT32_WRITE_TEST) -DTUNIX_PRIV_EXEC_TEST=$(PRIV_EXEC_TEST) -DTUNIX_EXT2_WRITE_TEST=$(EXT2_WRITE_TEST) -DTUNIX_DISK_EXEC_TEST=$(DISK_EXEC_TEST) -DTUNIX_EXT2_TEST=$(EXT2_TEST) -DTUNIX_FAT32_TEST=$(FAT32_TEST) -DTUNIX_N100_NIC_TEST=$(N100_NIC_TEST) -DTUNIX_NIC_BOOT_TEST=$(NIC_BOOT_TEST) -DTUNIX_NIC_MULTI_TEST=$(NIC_MULTI_TEST) -DTUNIX_NETWORK_OWNERS=$(NETWORK_OWNERS) -DTUNIX_NETWORK_BENCHMARK=$(NETWORK_BENCHMARK) -DTUNIX_NETWORK_DIRECT_SPINS=$(NETWORK_DIRECT_SPINS) -DTUNIX_NIC_QUEUE_ENTRIES=$(NIC_QUEUE_ENTRIES) -DTUNIX_NIC_BATCH=$(NIC_BATCH) -DTUNIX_NIC_SHARED_EVENTS=$(NIC_SHARED_EVENTS) -DTUNIX_NETWORK_CHECKSUM_AVX2=$(NETWORK_CHECKSUM_AVX2) -DTUNIX_NETWORK_BENCH_WAIT=$(NETWORK_BENCH_WAIT) -DTUNIX_NETWORK_BENCH_FAMILY=$(NETWORK_BENCH_FAMILY) -DTUNIX_NIC_LAB=$(NIC_LAB) -DTUNIX_IOMMU_QUEUE_TEST=$(IOMMU_QUEUE_TEST) -DTUNIX_IOMMU_RETIRE_TEST=$(IOMMU_RETIRE_TEST) -DTUNIX_IOMMU_USER_LAB=$(IOMMU_USER_LAB) -DTUNIX_BASH=$(BASH) -DTUNIX_BUSYBOX=$(BUSYBOX) -DTUNIX_SERVICE_DEMO=$(SERVICE_DEMO) -DTUNIX_SERVICE_BENCHMARK=$(SERVICE_BENCHMARK) -DTUNIX_SELF_TESTS=$(SELF_TESTS) -DTUNIX_PERF_TESTS=$(PERF_TESTS) -DTUNIX_IPC_BENCHMARK=$(IPC_BENCHMARK) -DTUNIX_TASK_SCALE_COUNT=$(TASK_SCALE_COUNT) -DTUNIX_TASK_SCALE_ROUNDS=$(TASK_SCALE_ROUNDS) $(SERVICE_TEST_CPPFLAGS) $(USER_EXTRA_CPPFLAGS) $(USER_FLAGS) -MMD -MP -c "$<" -o "$@"
$(BUILD_DIR)/userspace/%.o: userspace/%.S mk/userspace.mk
	@mkdir -p "$(@D)"
	$(CC) -m64 -g -c "$<" -o "$@"
USER_SHA256 := $(addprefix $(BUILD_DIR)/userspace/services/user/,sha256.o sha256_ni.o)
# A diagnostic PID 1 has no interactive/service or self-test startup path.
ifeq ($(DIAGNOSTIC_BOOT),1)
$(BUILD_DIR)/userspace/init.elf: $(BUILD_DIR)/userspace/diagnostic/main.o $(BUILD_DIR)/userspace/diagnostic/wait.o
else ifeq ($(HARDWARE_SURVEY),1)
$(BUILD_DIR)/userspace/init.elf: $(BUILD_DIR)/userspace/diagnostic/survey.o $(USER_SHA256)
else
$(BUILD_DIR)/userspace/init.elf: $(BUILD_DIR)/userspace/tests/vm.o $(BUILD_DIR)/userspace/tests/tuning.o $(BUILD_DIR)/userspace/tests/mount_namespaces.o $(BUILD_DIR)/userspace/tests/process_accounting.o $(BUILD_DIR)/userspace/tests/device_queue.o $(BUILD_DIR)/userspace/tests/device_retirement.o $(BUILD_DIR)/userspace/tests/device.o $(BUILD_DIR)/userspace/init/main.o \
  $(BUILD_DIR)/userspace/tests/libc_port.o $(BUILD_DIR)/userspace/tests/network_runtime.o $(BUILD_DIR)/userspace/tests/network_nic_queue.o $(BUILD_DIR)/userspace/tests/network_internet.o $(BUILD_DIR)/userspace/tests/network_udp.o $(BUILD_DIR)/userspace/tests/network_tcp.o $(BUILD_DIR)/userspace/tests/network_dns_wire.o $(BUILD_DIR)/userspace/tests/network_dns_transaction.o $(BUILD_DIR)/userspace/tests/network_dns_answer.o $(BUILD_DIR)/userspace/tests/network_dns_pending.o $(BUILD_DIR)/userspace/tests/network_dns_socket.o $(BUILD_DIR)/userspace/tests/network_dns_owner.o $(BUILD_DIR)/userspace/tests/network_dns_service.o $(BUILD_DIR)/userspace/tests/network_dns_domains.o $(BUILD_DIR)/userspace/tests/network_dhcp4.o $(BUILD_DIR)/userspace/tests/network_ipv6.o $(BUILD_DIR)/userspace/tests/network_dhcp6.o $(BUILD_DIR)/userspace/tests/libc_network.o $(BUILD_DIR)/userspace/tests/state.o $(BUILD_DIR)/userspace/tests/libc_random_spawn.o $(BUILD_DIR)/userspace/tests/libc_io.o $(BUILD_DIR)/userspace/tests/libc_expansion.o $(BUILD_DIR)/userspace/tests/libc_strings.o $(BUILD_DIR)/userspace/tests/libc_alloc.o $(BUILD_DIR)/userspace/tests/libc_stdio.o $(BUILD_DIR)/userspace/tests/libc_format.o $(BUILD_DIR)/userspace/tests/bash.o $(BUILD_DIR)/userspace/tests/libc_time.o $(BUILD_DIR)/userspace/tests/libc_itimer.o $(BUILD_DIR)/userspace/tests/libc_posix.o $(BUILD_DIR)/userspace/tests/libc_sort.o $(BUILD_DIR)/userspace/tests/libc_jump.o $(BUILD_DIR)/userspace/tests/libc_scan.o $(BUILD_DIR)/userspace/tests/libc_environment.o $(BUILD_DIR)/userspace/tests/pthread.o \
  $(BUILD_DIR)/userspace/tests/sync.o $(BUILD_DIR)/userspace/tests/wait.o $(BUILD_DIR)/userspace/tests/fork.o $(BUILD_DIR)/userspace/tests/capability.o $(BUILD_DIR)/userspace/tests/credentials.o $(BUILD_DIR)/userspace/tests/ipc.o $(BUILD_DIR)/userspace/tests/ipc_rights.o $(BUILD_DIR)/userspace/tests/services.o $(BUILD_DIR)/userspace/tests/shared_memory.o $(BUILD_DIR)/userspace/tests/pshared.o $(BUILD_DIR)/userspace/tests/event_wait.o $(BUILD_DIR)/userspace/tests/ring.o $(BUILD_DIR)/userspace/tests/resources.o $(BUILD_DIR)/userspace/tests/stacks.o $(BUILD_DIR)/userspace/tests/identity.o $(BUILD_DIR)/userspace/tests/checked_copy_x86.o $(BUILD_DIR)/userspace/tests/checked_copy.o $(BUILD_DIR)/userspace/tests/fast_clock.o $(BUILD_DIR)/userspace/tests/terminal_direct.o $(BUILD_DIR)/userspace/tests/terminal_control.o $(BUILD_DIR)/userspace/tests/sysv_sem.o $(BUILD_DIR)/userspace/tests/sysv_msg.o $(BUILD_DIR)/userspace/tests/mqueue.o $(BUILD_DIR)/userspace/tests/named_memory.o $(BUILD_DIR)/userspace/tests/sysv_memory.o $(BUILD_DIR)/userspace/bench/tasks.o $(BUILD_DIR)/userspace/bench/sync.o $(BUILD_DIR)/userspace/bench/service.o $(BUILD_DIR)/userspace/bench/ipc.o
endif
$(BUILD_DIR)/userspace/init.elf: $(BUILD_DIR)/userspace/tests/mount_control.o $(BUILD_DIR)/userspace/tools/mount.o $(USER_COMMON) userspace/linker.ld mk/userspace.mk $(BUILD_DIR)/userspace/flags
	+$(USER_LD) -z shstk -pie --no-dynamic-linker -z now -z relro --gc-sections -o "$@" $(filter %.o,$^) $(USER_EXTRA_LIBRARIES)
$(BUILD_DIR)/userspace/tests/shared.o: userspace/tests/shared.cpp $(BUILD_DIR)/userspace/flags mk/userspace.mk
	@mkdir -p "$(@D)"
	$(CXX) $(USER_FLAGS) -fPIC -Iuserspace/include -Iinclude -MMD -MP -c "$<" -o "$@"
$(BUILD_DIR)/userspace/libtest.so: $(BUILD_DIR)/userspace/tests/shared.o userspace/tests/shared.versions
	+$(USER_LD) -z shstk -shared --hash-style=gnu -z pack-relative-relocs --version-script=userspace/tests/shared.versions -z now -z relro -soname libtest.so -o "$@" "$<"
$(BUILD_DIR)/userspace/ld.so: $(BUILD_DIR)/userspace/ldso/main.o $(BUILD_DIR)/userspace/ldso/entry.o $(BUILD_DIR)/userspace/libc/syscalls.o $(BUILD_DIR)/userspace/libc/memory_bootstrap.o
	+$(USER_LD) -z shstk -pie --no-dynamic-linker -z now -z relro --gc-sections -o "$@" $(filter %.o,$^)
$(BUILD_DIR)/userspace/child.elf: $(BUILD_DIR)/userspace/tests/compat.o $(BUILD_DIR)/userspace/tests/loader.o $(BUILD_DIR)/userspace/tests/child.o $(USER_COMMON) $(BUILD_DIR)/userspace/libtest.so
	+$(USER_LD) -z shstk -pie --export-dynamic --allow-shlib-undefined --hash-style=sysv -z now -z relro --dynamic-linker /lib/ld-tunix.so --gc-sections -o "$@" $(filter %.o,$^) -L$(BUILD_DIR)/userspace -ltest
$(BUILD_DIR)/userspace/keytest.elf: $(BUILD_DIR)/userspace/keytest/main.o $(USER_COMMON) userspace/linker.ld
	+$(USER_LD) -z shstk -pie --no-dynamic-linker -z now -z relro --gc-sections -o "$@" $(filter %.o,$^)
$(BUILD_DIR)/userspace/edu-drv.elf: $(BUILD_DIR)/userspace/services/edu/main.o $(USER_SERVICE_OBJECTS) $(USER_COMMON)
	+$(USER_LD) -z shstk -pie --no-dynamic-linker -z now -z relro --gc-sections -o "$@" $(filter %.o,$^)
-include $(BUILD_DIR)/userspace/tests/device_retirement.d
-include $(BUILD_DIR)/userspace/tests/device_queue.d
-include $(BUILD_DIR)/userspace/services/edu/main.d $(BUILD_DIR)/userspace/tests/device.d
$(BUILD_DIR)/userspace/service-demo.elf: $(BUILD_DIR)/userspace/services/demo/main.o $(USER_SERVICE_OBJECTS) $(USER_COMMON)
	+$(USER_LD) -z shstk -pie --no-dynamic-linker -z now -z relro --gc-sections -o "$@" $(filter %.o,$^)
-include $(BUILD_DIR)/userspace/services/demo/main.d
# Each pair links a record identity to its executable, independent of
# the signed role number. Drive dependencies and arguments from one list.
SERVICE_IMAGES := init:init edu:edu-drv nic:e1000e-drv virtio-net:virtio-net-drv \
  rtl8169:rtl8169-drv terminal:terminal-srv input:input-srv compat:compat-srv \
  stream:stream-srv network:network-srv user:user-srv storage:storage-srv \
  gpu:virtio-gpu-drv intel-gpu:intel-gpu-drv display-policy:display-srv \
  device-policy:device-srv audio:audio-srv virtio-snd:virtio-snd-drv hda:hda-drv \
  usb-audio:usb-audio-drv
service_record = $(firstword $(subst :, ,$1))
service_image = $(BUILD_DIR)/userspace/$(lastword $(subst :, ,$1)).elf
SERVICE_SIGN_FILES := $(addprefix $(BUILD_DIR)/service-signing/,trust.bin \
  $(foreach pair,$(SERVICE_IMAGES),$(call service_record,$(pair)).record))
.PHONY: force-service-signing
$(SERVICE_SIGN_FILES) &: $(foreach pair,$(SERVICE_IMAGES),$(call service_image,$(pair))) \
    tools/sign_services.py force-service-signing
	$(PYTHON) tools/sign_services.py --output "$(BUILD_DIR)/service-signing" \
	  $(foreach pair,$(SERVICE_IMAGES),--$(call service_record,$(pair)) "$(call service_image,$(pair))")

BOOT_CHECKERS := $(addprefix $(BUILD_DIR)/userspace/,boot-e2fsck boot-fsck.fat)
BOOT_CHECKERS_DIR := $(BUILD_DIR)/boot-checkers
.PHONY: boot-checkers
boot-checkers root-programs: $(BOOT_CHECKERS)
$(BOOT_CHECKERS) &: sdk ports/e2fsprogs/package.json ports/dosfstools/package.json
ifeq ($(strip $(BOOT_CHECKERS_LOCK)),)
	+$(PYTHON) tools/tpkg.py lock create --runtime-only $(TPKG_SELECTION_FLAGS) \
	  --build-dir "$(BOOT_CHECKERS_DIR)" --sdk "$(abspath $(BUILD_DIR)/sdk)" \
	  --feature e2fsprogs.recovery=on --feature dosfstools.recovery=on "$(BOOT_CHECKERS_DIR)/boot-checkers.lock" e2fsprogs dosfstools
else
	$(PYTHON) tools/tpkg.py lock stage --build-dir "$(BOOT_CHECKERS_DIR)" --sdk "$(abspath $(BUILD_DIR)/sdk)" "$(BOOT_CHECKERS_LOCK)"
endif
	@mkdir -p "$(BUILD_DIR)/userspace"
	@for pair in e2fsprogs:e2fsck dosfstools:fsck.fat; do \
	  program=$${pair#*:}; src="$(BOOT_CHECKERS_DIR)/$(if $(strip $(BOOT_CHECKERS_LOCK)),ports-root,packages/$${pair%:*}/root)/usr/sbin/$$program"; \
	  dst="$(BUILD_DIR)/userspace/boot-$$program"; \
	  objcopy --strip-debug "$$src" "$$dst.tmp" && \
	  { cmp -s "$$dst.tmp" "$$dst" && rm "$$dst.tmp" || mv "$$dst.tmp" "$$dst"; } || exit 1; \
	done

# Qualify a GPU installed solely on disk, including the absence of recovery
# image bytes and launch authority from the embedded image catalog.
DISPLAY_DISK_ONLY_TEST ?= 0
$(BUILD_DIR)/userspace/display-recovery-flags: force-user-flags
	@mkdir -p "$(@D)"
	@printf '%s\n' '$(DISPLAY_DISK_ONLY_TEST)' > "$@.tmp"
	@cmp -s "$@.tmp" "$@" || cp "$@.tmp" "$@"

DISPLAY_RECOVERY_OBJECTS = $(addprefix $(BUILD_DIR)/kernel/,arch/x86_64/user_images.o fs/vfs.o security/service_image.o)
$(DISPLAY_RECOVERY_OBJECTS): $(BUILD_DIR)/userspace/display-recovery-flags
$(DISPLAY_RECOVERY_OBJECTS): private CPPFLAGS += -DTUNIX_DISPLAY_DISK_ONLY_TEST=$(DISPLAY_DISK_ONLY_TEST)

$(BUILD_DIR)/kernel/arch/x86_64/user_images.o: private CPPFLAGS += \
  -DTUNIX_USB_AUDIO_ELF='"$(abspath $(BUILD_DIR)/userspace/usb-audio-drv.elf)"' \
  -DTUNIX_USB_AUDIO_RECORD='"$(abspath $(BUILD_DIR)/service-signing/usb-audio.record)"' \
  -DTUNIX_HDA_ELF='"$(abspath $(BUILD_DIR)/userspace/hda-drv.elf)"' \
  -DTUNIX_HDA_RECORD='"$(abspath $(BUILD_DIR)/service-signing/hda.record)"' \
  -DTUNIX_SOUND_ELF='"$(abspath $(BUILD_DIR)/userspace/virtio-snd-drv.elf)"' \
  -DTUNIX_SOUND_RECORD='"$(abspath $(BUILD_DIR)/service-signing/virtio-snd.record)"' \
  -DTUNIX_AUDIO_ELF='"$(abspath $(BUILD_DIR)/userspace/audio-srv.elf)"' \
  -DTUNIX_AUDIO_RECORD='"$(abspath $(BUILD_DIR)/service-signing/audio.record)"' \
  -DTUNIX_AUDIOCTL_ELF='"$(abspath $(BUILD_DIR)/userspace/audioctl.elf)"' \
  -DTUNIX_AUDIO_SO='"$(abspath $(BUILD_DIR)/userspace/libtunix-audio.so.1)"' \
  -DTUNIX_DEVICE_POLICY_ELF='"$(abspath $(BUILD_DIR)/userspace/device-srv.elf)"' \
  -DTUNIX_DEVICE_POLICY_RECORD='"$(abspath $(BUILD_DIR)/service-signing/device-policy.record)"' \
  -DTUNIX_DEVCTL_ELF='"$(abspath $(BUILD_DIR)/userspace/devctl.elf)"' \
  -DTUNIX_DEVICE_SO='"$(abspath $(BUILD_DIR)/userspace/libtunix-device.so.1)"'
$(BUILD_DIR)/kernel/arch/x86_64/user_images.o: kernel/arch/x86_64/user_images.S userspace/services/device/10-defaults.rules $(USER_ELFS) $(SERVICE_SIGN_FILES) $(if $(filter 1,$(ROOT_DISK)),$(BOOT_CHECKERS))
	@mkdir -p "$(@D)"
	$(CC) $(CPPFLAGS) $(ASFLAGS) -DTUNIX_INTEL_GPU_ELF='"$(abspath $(BUILD_DIR)/userspace/intel-gpu-drv.elf)"' -DTUNIX_INTEL_GPU_RECORD='"$(abspath $(BUILD_DIR)/service-signing/intel-gpu.record)"' -DTUNIX_DISPLAY_POLICY_ELF='"$(abspath $(BUILD_DIR)/userspace/display-srv.elf)"' -DTUNIX_SERVICE_DISPLAY_POLICY_RECORD='"$(abspath $(BUILD_DIR)/service-signing/display-policy.record)"' -DTUNIX_GPU_ELF='"$(abspath $(BUILD_DIR)/userspace/virtio-gpu-drv.elf)"' -DTUNIX_SERVICE_GPU_RECORD='"$(abspath $(BUILD_DIR)/service-signing/gpu.record)"' -DTUNIX_STORAGE_ELF='"$(abspath $(BUILD_DIR)/userspace/storage-srv.elf)"' -DTUNIX_SERVICE_STORAGE_RECORD='"$(abspath $(BUILD_DIR)/service-signing/storage.record)"' -DTUNIX_LOGIN_ELF='"$(abspath $(BUILD_DIR)/userspace/login.elf)"' -DTUNIX_USER_ELF='"$(abspath $(BUILD_DIR)/userspace/user-srv.elf)"' -DTUNIX_SERVICE_USER_RECORD='"$(abspath $(BUILD_DIR)/service-signing/user.record)"' -DTUNIX_NETWORK_ELF='"$(abspath $(BUILD_DIR)/userspace/network-srv.elf)"' -DTUNIX_SERVICE_NETWORK_RECORD='"$(abspath $(BUILD_DIR)/service-signing/network.record)"' -DTUNIX_STREAM_ELF='"$(abspath $(BUILD_DIR)/userspace/stream-srv.elf)"' -DTUNIX_SERVICE_STREAM_RECORD='"$(abspath $(BUILD_DIR)/service-signing/stream.record)"' -DTUNIX_COMPAT_ELF='"$(abspath $(BUILD_DIR)/userspace/compat-srv.elf)"' -DTUNIX_COMPAT_RUN_ELF='"$(abspath $(BUILD_DIR)/userspace/compat-run.elf)"' -DTUNIX_SERVICE_COMPAT_RECORD='"$(abspath $(BUILD_DIR)/service-signing/compat.record)"' -DTUNIX_PROCESS_ELF='"$(abspath $(BUILD_DIR)/userspace/process.elf)"' -DTUNIX_POWER_ELF='"$(abspath $(BUILD_DIR)/userspace/power.elf)"' -DTUNIX_INPUT_ELF='"$(abspath $(BUILD_DIR)/userspace/input-srv.elf)"' -DTUNIX_SERVICE_INPUT_RECORD='"$(abspath $(BUILD_DIR)/service-signing/input.record)"' -DTUNIX_TERMINAL_ELF='"$(abspath $(BUILD_DIR)/userspace/terminal-srv.elf)"' -DTUNIX_SERVICE_TERMINAL_RECORD='"$(abspath $(BUILD_DIR)/service-signing/terminal.record)"' -DTUNIX_NIC_INFO_ELF='"$(abspath $(BUILD_DIR)/userspace/nic-info.elf)"' -DVIRTIO_NET_ELF='"$(abspath $(BUILD_DIR)/userspace/virtio-net-drv.elf)"' -DVIRTIO_NET_RECORD='"$(abspath $(BUILD_DIR)/service-signing/virtio-net.record)"'  -DRTL8169_ELF='"$(abspath $(BUILD_DIR)/userspace/rtl8169-drv.elf)"' -DRTL8169_RECORD='"$(abspath $(BUILD_DIR)/service-signing/rtl8169.record)"' -DTUNIX_NIC_DRIVER_ELF='"$(abspath $(BUILD_DIR)/userspace/e1000e-drv.elf)"' -DTUNIX_SERVICE_NIC_RECORD='"$(abspath $(BUILD_DIR)/service-signing/nic.record)"' -DTUNIX_SERVICE_TRUST='"$(abspath $(BUILD_DIR)/service-signing/trust.bin)"' -DTUNIX_SERVICE_INIT_RECORD='"$(abspath $(BUILD_DIR)/service-signing/init.record)"' -DTUNIX_SERVICE_EDU_RECORD='"$(abspath $(BUILD_DIR)/service-signing/edu.record)"' -DTUNIX_EDU_DRIVER_ELF='"$(abspath $(BUILD_DIR)/userspace/edu-drv.elf)"' -DTUNIX_SERVICE_DEMO_ELF='"$(abspath $(BUILD_DIR)/userspace/service-demo.elf)"' -DTUNIX_BUSYBOX_ELF='"$(abspath $(BUILD_DIR)/userspace/busybox.elf)"' -DTUNIX_BASH_ELF='"$(abspath $(BUILD_DIR)/userspace/bash.elf)"' -DTUNIX_INIT_ELF='"$(abspath $(word 1,$(USER_ELFS)))"' \
	  -DTUNIX_BOOT_E2FSCK='"$(abspath $(BUILD_DIR)/userspace/boot-e2fsck)"' -DTUNIX_BOOT_FSCK_FAT='"$(abspath $(BUILD_DIR)/userspace/boot-fsck.fat)"' \
	  -DTUNIX_CHILD_ELF='"$(abspath $(word 2,$(USER_ELFS)))"' \
	  -DTUNIX_LDSO_ELF='"$(abspath $(word 4,$(USER_ELFS)))"' \
	  -DTUNIX_OBSERVESO_ELF='"$(abspath $(BUILD_DIR)/userspace/libtunix-observe.so)"' -DTUNIX_LOADERSO_ELF='"$(abspath $(BUILD_DIR)/userspace/libloader.so)"' -DTUNIX_TESTSO_ELF='"$(abspath $(word 5,$(USER_ELFS)))"' \
	  -DTUNIX_KEYTEST_ELF='"$(abspath $(word 3,$(USER_ELFS)))"' -c "$<" -o "$@"
-include $(BUILD_DIR)/userspace/diagnostic/main.d $(BUILD_DIR)/userspace/diagnostic/wait.d
-include $(USER_COMMON:.o=.d) $(BUILD_DIR)/userspace/init/main.d \
  $(BUILD_DIR)/userspace/tests/child.d $(BUILD_DIR)/userspace/keytest/main.d \
  $(BUILD_DIR)/userspace/ldso/main.d $(BUILD_DIR)/userspace/tests/pthread.d \
  $(BUILD_DIR)/userspace/tests/sync.d $(BUILD_DIR)/userspace/tests/wait.d $(BUILD_DIR)/userspace/tests/fork.d $(BUILD_DIR)/userspace/tests/capability.d $(BUILD_DIR)/userspace/tests/credentials.d $(BUILD_DIR)/userspace/tests/ipc.d $(BUILD_DIR)/userspace/tests/ipc_rights.d $(BUILD_DIR)/userspace/tests/services.d $(BUILD_DIR)/userspace/tests/shared_memory.d $(BUILD_DIR)/userspace/tests/pshared.d $(BUILD_DIR)/userspace/tests/event_wait.d $(BUILD_DIR)/userspace/tests/ring.d $(BUILD_DIR)/userspace/tests/resources.d $(BUILD_DIR)/userspace/tests/identity.d $(BUILD_DIR)/userspace/tests/terminal_control.d $(BUILD_DIR)/userspace/tests/sysv_sem.d $(BUILD_DIR)/userspace/tests/sysv_msg.d $(BUILD_DIR)/userspace/tests/mqueue.d $(BUILD_DIR)/userspace/tests/named_memory.d $(BUILD_DIR)/userspace/tests/sysv_memory.d $(BUILD_DIR)/userspace/bench/tasks.d $(BUILD_DIR)/userspace/bench/sync.d $(BUILD_DIR)/userspace/bench/service.d $(BUILD_DIR)/userspace/bench/ipc.d \
  $(BUILD_DIR)/userspace/tests/shared.d

# Fetch/patch only: this target does not claim a native Bash build yet.
.PHONY: bash-source
bash-source:
	$(PYTHON) tools/prepare-bash.py --build-dir "$(BUILD_DIR)"

-include $(BUILD_DIR)/userspace/tests/libc_strings.d

-include $(BUILD_DIR)/userspace/tests/libc_alloc.d

-include $(BUILD_DIR)/userspace/tests/libc_stdio.d

# Upstream's formatter intentionally falls through its format-state cases.
$(USER_FORMAT_OBJECTS): USER_CFLAGS += -Wno-implicit-fallthrough

-include $(BUILD_DIR)/userspace/tests/libc_format.d

-include $(BUILD_DIR)/userspace/tests/libc_scan.d $(BUILD_DIR)/userspace/tests/libc_environment.d

$(BUILD_DIR)/userspace/libc/jump.o: include/tunix/jump.h

-include $(BUILD_DIR)/userspace/tests/libc_jump.d

# Native static link probes and ports share the exact bundled libc objects.
$(BUILD_DIR)/userspace/libc.a: $(filter-out $(BUILD_DIR)/userspace/libc/entry.o,$(USER_COMMON))
	@rm -f "$@"
	$(USER_AR) rcs "$@" $^
.PHONY: native-libc
native-libc: $(BUILD_DIR)/userspace/libc.a $(BUILD_DIR)/userspace/libc/entry.o

-include $(BUILD_DIR)/userspace/tests/libc_sort.d

.PHONY: bash-configure bash-build
PORT_SDK ?=
bash-configure: native-libc
	+$(PYTHON) tools/build-bash.py --build-dir "$(BUILD_DIR)" --cc "$(CC)" --ar "$(USER_AR)" --ranlib "$(USER_RANLIB)" $(if $(PORT_SDK),--sdk "$(PORT_SDK)") --configure-only
bash-build: native-libc
	+$(PYTHON) tools/build-bash.py --build-dir "$(BUILD_DIR)" --cc "$(CC)" --ar "$(USER_AR)" --ranlib "$(USER_RANLIB)" $(if $(PORT_SDK),--sdk "$(PORT_SDK)")

-include $(BUILD_DIR)/userspace/tests/libc_posix.d

# Execute only pure port helpers in a hosted harness; never run a native ELF on
# the host or treat this as kernel/terminal integration coverage.
.PHONY: test-bash-support
test-bash-support: bash-configure
	rm -f "$(BUILD_DIR)/ports/bash-native-build/lib/sh/shtty.o"
	env -u MAKEFLAGS -u MFLAGS -u MAKEOVERRIDES -u MAKELEVEL $(MAKE) -C "$(BUILD_DIR)/ports/bash-native-build/lib/sh" shtty.o
	$(PYTHON) tools/native-cc.py --build-dir "$(BUILD_DIR)" --cc "$(CC)" -c tests/bash_support_test.c -o "$(BUILD_DIR)/ports/bash-support-test.o"
	$(HOST_CXX) -Wl,--gc-sections -o "$(BUILD_DIR)/ports/bash-support-test" "$(BUILD_DIR)/ports/bash-support-test.o" "$(BUILD_DIR)/ports/bash-native-build/lib/sh/shtty.o"
	"$(BUILD_DIR)/ports/bash-support-test"
	@echo 'PASS: native Bash terminal mode helpers (hosted)'

$(USER_TIME_OBJECTS): USER_CFLAGS += -Wno-implicit-fallthrough

-include $(BUILD_DIR)/userspace/tests/libc_time.d

$(BUILD_DIR)/userspace/bash.elf: $(BUILD_DIR)/userspace/libc.a $(BUILD_DIR)/userspace/libc/entry.o tools/build-bash.py tools/native-cc.py tools/prepare-bash.py ports/bash/upstream.json ports/bash/config.site ports/bash/patches/series $(wildcard ports/bash/patches/*.patch) userspace/linker.ld
	+$(PYTHON) tools/build-bash.py --build-dir "$(BUILD_DIR)" --cc "$(CC)" --ar "$(USER_AR)" --ranlib "$(USER_RANLIB)"
	$(CROSS)objcopy --strip-debug "$(BUILD_DIR)/ports/bash-native-build/bash" "$@"

-include $(BUILD_DIR)/userspace/tests/bash.d

$(BUILD_DIR)/userspace/e1000e-drv.elf: $(BUILD_DIR)/userspace/services/nic/e1000e.o $(USER_COMMON)
	+$(USER_LD) -z shstk -pie --no-dynamic-linker -z now -z relro --gc-sections -o "$@" $(filter %.o,$^)
$(BUILD_DIR)/userspace/virtio-net-drv.elf: $(BUILD_DIR)/userspace/services/nic/virtio-net.o $(USER_COMMON)
	+$(USER_LD) -z shstk -pie --no-dynamic-linker -z now -z relro --gc-sections -o "$@" $(filter %.o,$^)
$(BUILD_DIR)/userspace/rtl8169-drv.elf: $(BUILD_DIR)/userspace/services/nic/rtl8169.o $(BUILD_DIR)/userspace/services/nic/rtl8169/firmware.o $(USER_COMMON)
	+$(USER_LD) -z shstk -pie --no-dynamic-linker -z now -z relro --gc-sections -o "$@" $(filter %.o,$^)
-include $(BUILD_DIR)/userspace/services/nic/e1000e.d $(BUILD_DIR)/userspace/services/nic/virtio-net.d $(BUILD_DIR)/userspace/services/nic/rtl8169.d

ifneq ($(DIAGNOSTIC_BOOT),1)
$(BUILD_DIR)/userspace/init.elf: $(BUILD_DIR)/userspace/tests/nic.o $(BUILD_DIR)/userspace/tests/network_benchmark.o
endif
-include $(BUILD_DIR)/userspace/tests/nic.d $(BUILD_DIR)/userspace/tests/network_benchmark.d

$(BUILD_DIR)/userspace/nic-info.elf: $(BUILD_DIR)/userspace/tools/nic_info.o $(USER_COMMON)
	+$(USER_LD) -z shstk -pie --no-dynamic-linker -z now -z relro --gc-sections -o "$@" $(filter %.o,$^)
-include $(BUILD_DIR)/userspace/tools/nic_info.d

# Disk fixtures are deliberately absent from USER_ELFS and the embedded root.
DISK_TLS_LIBS := $(foreach i,$(shell seq 1 72),$(BUILD_DIR)/userspace/libdisk-tls-$(i).so)
.PHONY: disk-exec-programs
disk-exec-programs: $(BUILD_DIR)/userspace/disk-static.elf $(BUILD_DIR)/userspace/disk-dynamic.elf $(BUILD_DIR)/userspace/libdisk.so $(BUILD_DIR)/userspace/libdisk-tls-73.so $(BUILD_DIR)/userspace/ld.so $(BUILD_DIR)/userspace/libtest.so
$(BUILD_DIR)/userspace/disk-static.elf: $(BUILD_DIR)/userspace/tests/disk_static.o $(USER_COMMON)
	+$(USER_LD) -z shstk -pie --no-dynamic-linker -z now -z relro --gc-sections -o "$@" $(filter %.o,$^)
$(BUILD_DIR)/userspace/tests/disk_shared.o: userspace/tests/disk_shared.cpp $(BUILD_DIR)/userspace/flags
	@mkdir -p "$(@D)"
	$(CXX) $(USER_FLAGS) -fPIC -Iuserspace/include -Iinclude -MMD -MP -c "$<" -o "$@"
$(BUILD_DIR)/userspace/libdisk.so: $(BUILD_DIR)/userspace/tests/disk_shared.o
	+$(USER_LD) -z shstk -shared --hash-style=sysv -z now -z relro -soname libdisk.so -o "$@" "$<"
$(BUILD_DIR)/userspace/tests/disk_tls_%.o: userspace/tests/disk_tls.cpp $(BUILD_DIR)/userspace/flags
	@mkdir -p "$(@D)"
	$(CXX) $(USER_FLAGS) -fPIC -DDISK_TLS_ID=$* -c "$<" -o "$@"
$(BUILD_DIR)/userspace/libdisk-tls-%.so: $(BUILD_DIR)/userspace/tests/disk_tls_%.o
	+$(USER_LD) -z shstk -shared --hash-style=sysv -z now -z relro -soname "$(@F)" -o "$@" "$<"
$(BUILD_DIR)/userspace/disk-dynamic.elf: $(BUILD_DIR)/userspace/tests/disk_dynamic.o $(USER_COMMON) $(BUILD_DIR)/userspace/libdisk.so $(DISK_TLS_LIBS)
	+$(USER_LD) -z shstk -pie --export-dynamic --allow-shlib-undefined --hash-style=sysv -z now -z relro --dynamic-linker /mnt/ld-disk.so --gc-sections -o "$@" $(filter %.o,$^) -L$(BUILD_DIR)/userspace -ldisk $(DISK_TLS_LIBS)

ifneq ($(DIAGNOSTIC_BOOT),1)
$(BUILD_DIR)/userspace/init.elf: $(BUILD_DIR)/userspace/tests/filesystem.o
endif
-include $(BUILD_DIR)/userspace/tests/filesystem.d

USER_ELFS += $(BUILD_DIR)/userspace/getfacl.elf $(BUILD_DIR)/userspace/setfacl.elf
userspace: $(BUILD_DIR)/userspace/getfacl.elf $(BUILD_DIR)/userspace/setfacl.elf
$(BUILD_DIR)/userspace/getfacl.elf: $(BUILD_DIR)/userspace/tools/getfacl.o $(USER_COMMON) userspace/linker.ld
	+$(USER_LD) -z shstk -pie --no-dynamic-linker -z now -z relro --gc-sections -o "$@" $(filter %.o,$^)
$(BUILD_DIR)/userspace/setfacl.elf: $(BUILD_DIR)/userspace/tools/setfacl.o $(USER_COMMON) userspace/linker.ld
	+$(USER_LD) -z shstk -pie --no-dynamic-linker -z now -z relro --gc-sections -o "$@" $(filter %.o,$^)
-include $(BUILD_DIR)/userspace/tools/getfacl.d $(BUILD_DIR)/userspace/tools/setfacl.d

.PHONY: privileged-programs
privileged-programs: $(BUILD_DIR)/userspace/privileged-static.elf $(BUILD_DIR)/userspace/privileged-dynamic.elf
$(BUILD_DIR)/userspace/privileged-static.elf: $(BUILD_DIR)/userspace/tests/privileged.o $(USER_COMMON)
	+$(USER_LD) -z shstk -pie --no-dynamic-linker -z now -z relro --gc-sections -o "$@" $(filter %.o,$^)
$(BUILD_DIR)/userspace/tests/privileged_dynamic.o: userspace/tests/privileged.cpp $(BUILD_DIR)/userspace/flags
	@mkdir -p "$(@D)"
	$(CXX) $(USER_FLAGS) -DPRIVILEGED_DYNAMIC -Iuserspace/include -Iinclude -MMD -MP -c "$<" -o "$@"
$(BUILD_DIR)/userspace/privileged-dynamic.elf: $(BUILD_DIR)/userspace/tests/privileged_dynamic.o $(USER_COMMON) $(BUILD_DIR)/userspace/libtest.so
	+$(USER_LD) -z shstk -pie --export-dynamic --allow-shlib-undefined --hash-style=sysv -z now -z relro --dynamic-linker /mnt/ld-priv.so --gc-sections -o "$@" $(filter %.o,$^) -L$(BUILD_DIR)/userspace -ltest
-include $(BUILD_DIR)/userspace/tests/privileged.d $(BUILD_DIR)/userspace/tests/privileged_dynamic.d

.PHONY: root-programs
root-programs: userspace $(BUILD_DIR)/userspace/root-demo.elf
$(BUILD_DIR)/userspace/root-demo.elf: $(BUILD_DIR)/userspace/tests/mount_control.o $(BUILD_DIR)/userspace/tools/root_demo.o $(USER_COMMON)
	+$(USER_LD) -z shstk -pie --no-dynamic-linker -z now -z relro --gc-sections -o "$@" $(filter %.o,$^)

# Native BusyBox build, installation manifest and disposable guest qualification.
.PHONY: busybox-source busybox-build
busybox-source:
	$(PYTHON) tools/build-busybox.py --build-dir "$(BUILD_DIR)" --source-only
# The driver fingerprints the complete native inputs; unchanged default builds
# reuse the ELF, while source/header/wrapper/toolchain changes trigger a clean build.
.PHONY: force-busybox
busybox-build: $(BUILD_DIR)/userspace/busybox.elf
$(BUILD_DIR)/userspace/busybox.elf: native-libc force-busybox
	$(PYTHON) tools/build-busybox.py --build-dir "$(BUILD_DIR)" --cc "$(CC)" --ar "$(USER_AR)" --ranlib "$(USER_RANLIB)" $(if $(PORT_SDK),--sdk "$(PORT_SDK)")

.PHONY: test-libc-endian
test-libc-endian: native-libc
	$(PYTHON) tools/native-cc.py --build-dir "$(BUILD_DIR)" --cc "$(CC)" -c tests/libc_endian_test.c -o "$(BUILD_DIR)/userspace/endian-test.o"
	$(HOST_CXX) "$(BUILD_DIR)/userspace/endian-test.o" -o "$(BUILD_DIR)/userspace/endian-test"
	"$(BUILD_DIR)/userspace/endian-test"

.PHONY: test-libc-port
test-libc-port: native-libc
	$(PYTHON) tools/native-cc.py --build-dir "$(BUILD_DIR)" --cc "$(CC)" -fsanitize=address,undefined -c tests/libc_port_test.c -o "$(BUILD_DIR)/userspace/port-test.o"
	$(HOST_CXX) $(USER_FLAGS) -fsanitize=address,undefined -nostdinc -isystem "$(shell $(HOST_CXX) -print-file-name=include)" -Iuserspace/include -Iinclude -c userspace/libc/port.cpp -o "$(BUILD_DIR)/userspace/port-sanitized.o"
	$(HOST_CXX) -fsanitize=address,undefined -Wl,--gc-sections "$(BUILD_DIR)/userspace/port-test.o" "$(BUILD_DIR)/userspace/port-sanitized.o" -o "$(BUILD_DIR)/userspace/port-test"
	"$(BUILD_DIR)/userspace/port-test"

$(BUILD_DIR)/userspace/tests/libc_port.o: tests/libc_port_test.c $(BUILD_DIR)/userspace/flags tools/native-cc.py
	@mkdir -p "$(@D)"
	$(PYTHON) tools/native-cc.py --build-dir "$(BUILD_DIR)" --cc "$(CC)" -Dmain=tunix_libc_port_test -MMD -MP -c "$<" -o "$@"
-include $(BUILD_DIR)/userspace/tests/libc_port.d

.PHONY: test-native-cc
test-native-cc: native-libc
	$(PYTHON) tests/native_cc_test.py --build-dir "$(BUILD_DIR)" --cc "$(CC)"

.PHONY: test-busybox-host
test-busybox-host:
	$(PYTHON) tests/busybox_host_test.py --build-dir "$(BUILD_DIR)"

$(BUILD_DIR)/userspace/libc/upstream/musl/pattern/regcomp.o: USER_CFLAGS += -Wno-implicit-fallthrough
$(BUILD_DIR)/userspace/libc/upstream/musl/pattern/regerror.o: USER_CFLAGS += -Wno-unused-parameter

.PHONY: test-libc-pattern
test-libc-pattern: native-libc
	$(PYTHON) tests/libc_pattern_test.py --build-dir "$(BUILD_DIR)"

.PHONY: test-busybox
test-busybox: busybox-build check-qemu
	$(MAKE) -j4 disk root-programs native-libc BUILD_DIR="$(BUILD_DIR)/busybox-guest" ROOT_DISK=1 ROOT_BOOT_TEST=1 AHCI_BOOT=1 AHCI_TEST=0 IOMMU_BOOT=1 BASH=0 SELF_TESTS=0 SCHED_DEBUG=0
	$(PYTHON) tools/busybox_guest_test.py --build-dir "$(BUILD_DIR)/busybox-guest" --busybox "$(BUILD_DIR)/userspace/busybox.elf" --vendor "$(IOMMU_TEST_VENDOR)"

$(BUILD_DIR)/userspace/terminal-srv.elf: $(BUILD_DIR)/userspace/services/terminal/main.o $(BUILD_DIR)/userspace/services/terminal/pty.o $(BUILD_DIR)/userspace/services/terminal/discipline.o $(BUILD_DIR)/userspace/services/terminal/transactions.o $(USER_COMMON)
	+$(USER_LD) -z shstk -pie --no-dynamic-linker -z now -z relro --gc-sections -o "$@" $(filter %.o,$^)
-include $(addprefix $(BUILD_DIR)/userspace/services/terminal/,main.d pty.d discipline.d transactions.d)

ifneq ($(DIAGNOSTIC_BOOT),1)
$(BUILD_DIR)/userspace/init.elf: $(BUILD_DIR)/userspace/tests/pty.o $(BUILD_DIR)/userspace/tests/terminal_service.o
endif
-include $(BUILD_DIR)/userspace/tests/terminal_service.d $(BUILD_DIR)/userspace/tests/pty.d

ifneq ($(DIAGNOSTIC_BOOT),1)
$(BUILD_DIR)/userspace/init.elf: $(BUILD_DIR)/userspace/tests/busybox.o
endif
-include $(BUILD_DIR)/userspace/tests/busybox.d
ifeq ($(BUSYBOX),1)
$(BUILD_DIR)/userspace/tests/busybox.o: $(BUILD_DIR)/generated/busybox_applets.inc
$(BUILD_DIR)/userspace/tests/busybox.o: USER_EXTRA_CPPFLAGS := -I$(BUILD_DIR)/generated
endif

$(BUILD_DIR)/userspace/input-srv.elf: $(addprefix $(BUILD_DIR)/userspace/services/input/,main.o layout.o hid/keyboard.o) $(USER_COMMON)
	+$(USER_LD) -z shstk -pie --no-dynamic-linker -z now -z relro --gc-sections -o "$@" $(filter %.o,$^)
-include $(addprefix $(BUILD_DIR)/userspace/services/input/,main.d layout.d hid/keyboard.d)

$(BUILD_DIR)/userspace/display-srv.elf: $(BUILD_DIR)/userspace/services/display/policy/main.o $(BUILD_DIR)/userspace/services/user/client.o $(USER_COMMON)
	+$(USER_LD) -z shstk -pie --no-dynamic-linker -z now -z relro --gc-sections -o "$@" $(filter %.o,$^)
-include $(BUILD_DIR)/userspace/services/display/policy/main.d

$(BUILD_DIR)/userspace/power.elf: $(BUILD_DIR)/userspace/tools/power.o $(USER_COMMON)
	+$(USER_LD) -z shstk -pie --no-dynamic-linker -z now -z relro --gc-sections -o "$@" $(filter %.o,$^)
-include $(BUILD_DIR)/userspace/tools/power.d

$(BUILD_DIR)/userspace/process.elf: $(BUILD_DIR)/userspace/tools/account_switch.o $(BUILD_DIR)/userspace/tools/account_relay.o
-include $(BUILD_DIR)/userspace/tools/account_switch.d $(BUILD_DIR)/userspace/tools/account_relay.d
$(BUILD_DIR)/userspace/process.elf: $(BUILD_DIR)/userspace/tools/displayctl.o $(BUILD_DIR)/userspace/tools/workload.o $(BUILD_DIR)/userspace/tools/confine.o $(BUILD_DIR)/userspace/tools/user_admin.o $(BUILD_DIR)/userspace/services/user/client.o $(BUILD_DIR)/userspace/services/user/prompt.o
$(BUILD_DIR)/userspace/process.elf: $(BUILD_DIR)/userspace/tools/fscheck.o $(BUILD_DIR)/userspace/tools/mount.o $(BUILD_DIR)/userspace/tools/ptyrun.o $(BUILD_DIR)/userspace/tools/sysctl.o $(BUILD_DIR)/userspace/tools/fsbench.o $(BUILD_DIR)/userspace/tools/httpget.o $(BUILD_DIR)/userspace/tools/netcat.o $(BUILD_DIR)/userspace/tools/network_admin.o $(BUILD_DIR)/userspace/tools/network_dns.o $(BUILD_DIR)/userspace/tools/network_config.o $(BUILD_DIR)/userspace/tools/hardware.o $(BUILD_DIR)/userspace/tools/pci.o $(BUILD_DIR)/userspace/tools/kernel_log.o $(BUILD_DIR)/userspace/tools/sntp.o $(BUILD_DIR)/userspace/tools/ps.o $(BUILD_DIR)/userspace/tools/process.o $(USER_COMMON)
	+$(USER_LD) -z shstk -pie --no-dynamic-linker -z now -z relro --gc-sections -o "$@" $(filter %.o,$^)
-include $(BUILD_DIR)/userspace/tools/hardware.d $(BUILD_DIR)/userspace/tools/kernel_log.d $(BUILD_DIR)/userspace/tools/process.d $(BUILD_DIR)/userspace/tools/ps.d
-include $(BUILD_DIR)/userspace/tools/ptyrun.d $(BUILD_DIR)/userspace/tools/sysctl.d $(BUILD_DIR)/userspace/tools/fsbench.d $(BUILD_DIR)/userspace/tools/httpget.d $(BUILD_DIR)/userspace/tools/netcat.d $(BUILD_DIR)/userspace/tools/network_config.d $(BUILD_DIR)/userspace/tools/network_admin.d $(BUILD_DIR)/userspace/tools/network_dns.d

-include $(BUILD_DIR)/userspace/libc/loader.d

$(BUILD_DIR)/userspace/tests/loader_shared.o: userspace/tests/loader_shared.cpp $(BUILD_DIR)/userspace/flags
	@mkdir -p "$(@D)"
	$(CXX) $(USER_FLAGS) -fPIC -Iuserspace/include -Iinclude -MMD -MP -c "$<" -o "$@"
$(BUILD_DIR)/userspace/libloader.so: $(BUILD_DIR)/userspace/tests/loader_shared.o $(BUILD_DIR)/userspace/libtest.so
	+$(USER_LD) -z shstk -shared --hash-style=gnu -z pack-relative-relocs -z now -z relro -soname libloader.so -o "$@" "$<" -L$(BUILD_DIR)/userspace -ltest
-include $(BUILD_DIR)/userspace/tests/loader.d $(BUILD_DIR)/userspace/tests/loader_shared.d

# Source-port adapters remain separate from libc. Applications may opt into the
# static archive or load the native DSO; neither adds kernel authority.
.PHONY: device-library
device-library: $(addprefix $(BUILD_DIR)/userspace/,libtunix-device.so.1 libtunix-device.a)
DEVICE_CLIENT := $(BUILD_DIR)/userspace/device/client.o
DEVICE_MANAGER := $(addprefix $(BUILD_DIR)/userspace/services/device/,main.o rules.o)
$(DEVICE_CLIENT): private USER_FLAGS += -fPIC -fno-lto
$(BUILD_DIR)/userspace/libtunix-device.so.1: $(DEVICE_CLIENT)
	+$(USER_LD) -z shstk -shared --hash-style=sysv -z now -z relro -soname libtunix-device.so.1 -o "$@" "$<"
$(BUILD_DIR)/userspace/libtunix-device.a: $(DEVICE_CLIENT)
	$(USER_AR) rcs "$@" "$<"
$(BUILD_DIR)/userspace/device-srv.elf: $(DEVICE_MANAGER) $(DEVICE_CLIENT) $(USER_COMMON)
	+$(USER_LD) -z shstk -pie --no-dynamic-linker -z now -z relro --gc-sections -o "$@" $(filter %.o,$^)
$(BUILD_DIR)/userspace/devctl.elf: $(BUILD_DIR)/userspace/tools/devctl.o $(DEVICE_CLIENT) $(USER_COMMON)
	+$(USER_LD) -z shstk -pie --no-dynamic-linker -z now -z relro --gc-sections -o "$@" $(filter %.o,$^)
-include $(DEVICE_CLIENT:.o=.d) $(DEVICE_MANAGER:.o=.d) $(BUILD_DIR)/userspace/tools/devctl.d

.PHONY: compat-observe
compat-observe: $(BUILD_DIR)/userspace/libtunix-observe.so $(BUILD_DIR)/userspace/libtunix-observe.a
$(BUILD_DIR)/userspace/compat/observe.o: userspace/compat/observe.cpp $(BUILD_DIR)/userspace/flags mk/userspace.mk
	@mkdir -p "$(@D)"
	$(CXX) $(USER_FLAGS) -fPIC -Iuserspace/compat/include -Iuserspace/include -Iinclude -MMD -MP -c "$<" -o "$@"
$(BUILD_DIR)/userspace/libtunix-observe.so: $(BUILD_DIR)/userspace/compat/observe.o
	+$(USER_LD) -z shstk -shared --hash-style=sysv -z now -z relro -soname libtunix-observe.so -o "$@" "$<"
$(BUILD_DIR)/userspace/libtunix-observe.a: $(BUILD_DIR)/userspace/compat/observe.o
	$(USER_AR) rcs "$@" "$<"
-include $(BUILD_DIR)/userspace/compat/observe.d

-include $(BUILD_DIR)/userspace/tests/compat.d

-include $(BUILD_DIR)/userspace/tests/mount_namespaces.d

$(BUILD_DIR)/userspace/compat-srv.elf: $(BUILD_DIR)/userspace/services/compat/main.o $(USER_COMMON)
	+$(USER_LD) -z shstk -pie --no-dynamic-linker -z now -z relro --gc-sections -o "$@" $(filter %.o,$^)
$(BUILD_DIR)/userspace/compat-run.elf: $(BUILD_DIR)/userspace/compat/run.o $(USER_COMMON)
	+$(USER_LD) -z shstk -pie --no-dynamic-linker -z now -z relro --gc-sections -o "$@" $(filter %.o,$^)
-include $(BUILD_DIR)/userspace/services/compat/main.d $(BUILD_DIR)/userspace/compat/run.d

$(BUILD_DIR)/userspace/init.elf: $(BUILD_DIR)/userspace/tests/compatibility_service.o
-include $(BUILD_DIR)/userspace/tests/compatibility_service.d

$(BUILD_DIR)/userspace/stream-srv.elf: $(BUILD_DIR)/userspace/services/stream/main.o $(USER_COMMON)
	+$(USER_LD) -z shstk -pie --no-dynamic-linker -z now -z relro --gc-sections -o "$@" $(filter %.o,$^)
$(BUILD_DIR)/userspace/init.elf: $(BUILD_DIR)/userspace/tests/service_stream.o
-include $(BUILD_DIR)/userspace/services/stream/main.d $(BUILD_DIR)/userspace/tests/service_stream.d

# Track this benchmark-only flag independently: switching back to the normal
# demo must rebuild its request counts even when all general flags are unchanged.
DEPENDENCY_WARM ?= 0
DEPENDENCY_COMPETITORS ?= 0
DEPENDENCY_REQUEST_NS ?= 0
$(BUILD_DIR)/userspace/dependency-flags: force-user-flags
	@mkdir -p "$(@D)"
	@printf '%s\n' '$(DEPENDENCY_WARM) $(DEPENDENCY_COMPETITORS) $(DEPENDENCY_REQUEST_NS)' > "$@.tmp"
	@cmp -s "$@.tmp" "$@" || cp "$@.tmp" "$@"
$(BUILD_DIR)/userspace/services/demo/main.o: $(BUILD_DIR)/userspace/dependency-flags
$(BUILD_DIR)/userspace/services/demo/main.o: USER_EXTRA_CPPFLAGS += -DTUNIX_DEPENDENCY_WARM=$(DEPENDENCY_WARM) -DTUNIX_DEPENDENCY_COMPETITORS=$(DEPENDENCY_COMPETITORS) -DTUNIX_DEPENDENCY_REQUEST_NS=$(DEPENDENCY_REQUEST_NS)

# Early relocation must not recursively use dispatched libc primitives.
$(BUILD_DIR)/userspace/libc/early.o: private USER_FLAGS += -mgeneral-regs-only -fno-tree-loop-distribute-patterns

$(BUILD_DIR)/userspace/libc/memory.o: private USER_FLAGS += -mno-avx -mno-avx2 -fno-tree-vectorize -fno-tree-loop-distribute-patterns
$(BUILD_DIR)/userspace/libc/memory_bootstrap.o: private USER_FLAGS += -mgeneral-regs-only -fno-tree-loop-distribute-patterns

.PHONY: test-libc-network
test-libc-network: native-libc
	@mkdir -p "$(BUILD_DIR)/tests"
	$(HOST_CC) -std=c11 -ffreestanding -O2 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-pie -nostdinc -isystem "$(shell $(HOST_CC) -print-file-name=include)" -Iuserspace/include -Iinclude -c tests/libc_network_test.c -o "$(BUILD_DIR)/tests/libc_network_test.o"
	$(HOST_CXX) -std=c++20 -ffreestanding -O2 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-pie -no-pie -nostdinc -isystem "$(shell $(HOST_CXX) -print-file-name=include)" -Iuserspace/include -Iinclude userspace/libc/inet.cpp userspace/libc/netdb.cpp tests/support/netdb_no_provider.cpp "$(BUILD_DIR)/tests/libc_network_test.o" -o "$(BUILD_DIR)/tests/libc_network_test"
	"$(BUILD_DIR)/tests/libc_network_test"

$(BUILD_DIR)/userspace/tests/libc_network.o: tests/libc_network_test.c $(BUILD_DIR)/userspace/flags tools/native-cc.py
	@mkdir -p "$(@D)"
	$(PYTHON) tools/native-cc.py --build-dir "$(BUILD_DIR)" --cc "$(CC)" -Dmain=tunix_libc_network_test -MMD -MP -c "$<" -o "$@"
-include $(BUILD_DIR)/userspace/tests/libc_network.d

NETWORK_HOST_FLAGS = -std=c++20 -ffreestanding -O2 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-pie -nostdinc -isystem "$(shell $(HOST_CXX) -print-file-name=include)" -Iuserspace/include -Iinclude
NETWORK_RENAME := $(foreach name,inet_pton inet_ntop inet_aton inet_addr inet_ntoa htons ntohs htonl ntohl in6addr_any in6addr_loopback,-D$(name)=tunix_$(name))
.PHONY: test-inet-differential
test-libc-network: test-inet-differential test-netdb-allocation
test-inet-differential: $(BUILD_DIR)/tests/inet_differential_test
	$<
$(BUILD_DIR)/tests/inet-native.o: userspace/libc/inet.cpp userspace/include/arpa/inet.h userspace/include/netinet/in.h userspace/include/sys/socket.h mk/userspace.mk
	@mkdir -p "$(@D)"
	$(HOST_CXX) $(NETWORK_HOST_FLAGS) $(NETWORK_RENAME) -c "$<" -o "$@"
$(BUILD_DIR)/tests/inet_differential_test: tests/inet_differential_test.cpp $(BUILD_DIR)/tests/inet-native.o
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-pie -no-pie $^ -o "$@"

.PHONY: test-netdb-allocation
test-netdb-allocation:
	@mkdir -p "$(BUILD_DIR)/tests"
	$(HOST_CXX) $(NETWORK_HOST_FLAGS) -no-pie tests/netdb_allocation_test.cpp userspace/libc/inet.cpp userspace/libc/netdb.cpp tests/support/netdb_no_provider.cpp -Wl,--wrap=calloc,--wrap=free -o "$(BUILD_DIR)/tests/netdb_allocation_test"
	"$(BUILD_DIR)/tests/netdb_allocation_test"

$(BUILD_DIR)/userspace/tests/network_runtime.o: tests/network_runtime_test.cpp $(wildcard userspace/services/network/*.hpp) $(BUILD_DIR)/userspace/flags
	@mkdir -p "$(@D)"
	$(CXX) $(USER_FLAGS) -nostdinc -isystem "$(shell $(CXX) -print-file-name=include)" -Iuserspace/include -Iinclude -I. -MMD -MP -c "$<" -o "$@"
-include $(BUILD_DIR)/userspace/tests/network_runtime.d

$(BUILD_DIR)/userspace/tests/network_nic_queue.o: tests/network_nic_queue_test.cpp $(wildcard userspace/services/network/*.hpp) $(BUILD_DIR)/userspace/flags
	@mkdir -p "$(@D)"
	$(CXX) $(USER_FLAGS) -nostdinc -isystem "$(shell $(CXX) -print-file-name=include)" -Iuserspace/include -Iinclude -I. -MMD -MP -c "$<" -o "$@"
-include $(BUILD_DIR)/userspace/tests/network_nic_queue.d

$(BUILD_DIR)/userspace/network-srv.elf: $(BUILD_DIR)/userspace/services/network/main.o $(USER_COMMON)
	+$(USER_LD) -z shstk -pie --no-dynamic-linker -z now -z relro --gc-sections -o "$@" $(filter %.o,$^)
-include $(BUILD_DIR)/userspace/services/network/main.d

$(BUILD_DIR)/userspace/tests/network_internet.o: tests/network_internet_test.cpp tests/network_internet_owner_test.hpp $(wildcard userspace/services/network/internet/*.hpp) $(BUILD_DIR)/userspace/flags
	@mkdir -p "$(@D)"
	$(CXX) $(USER_FLAGS) -Iuserspace/include -Iinclude -I. -MMD -MP -c "$<" -o "$@"
-include $(BUILD_DIR)/userspace/tests/network_internet.d

$(BUILD_DIR)/userspace/tests/network_udp.o: tests/network_udp_test.cpp $(wildcard userspace/services/network/udp/*.hpp) $(BUILD_DIR)/userspace/flags
	@mkdir -p "$(@D)"
	$(CXX) $(USER_FLAGS) -Iuserspace/include -Iinclude -I. -MMD -MP -c "$<" -o "$@"
-include $(BUILD_DIR)/userspace/tests/network_udp.d

$(BUILD_DIR)/userspace/tests/network_tcp.o: tests/network_tcp_test.cpp $(wildcard userspace/services/network/tcp/*.hpp) $(BUILD_DIR)/userspace/flags
	@mkdir -p "$(@D)"
	$(CXX) $(USER_FLAGS) -nostdinc -isystem "$(shell $(CXX) -print-file-name=include)" -Iuserspace/include -Iinclude -I. -MMD -MP -c "$<" -o "$@"
-include $(BUILD_DIR)/userspace/tests/network_tcp.d

-include $(BUILD_DIR)/userspace/tests/tuning.d
-include $(BUILD_DIR)/userspace/tests/vm.d

$(BUILD_DIR)/userspace/services/nic/rtl8169/firmware.o: third_party/rtl8169/rtl8168h-2.fw third_party/rtl8169/LICENSE.firmware

$(BUILD_DIR)/userspace/tests/network_dns_wire.o: tests/network_dns_wire_test.cpp $(wildcard userspace/services/network/resolver/*.hpp) $(BUILD_DIR)/userspace/flags
	@mkdir -p "$(@D)"
	$(CXX) $(USER_FLAGS) -nostdinc -isystem "$(shell $(CXX) -print-file-name=include)" -Iuserspace/include -Iinclude -I. -MMD -MP -c "$<" -o "$@"
-include $(BUILD_DIR)/userspace/tests/network_dns_wire.d

$(BUILD_DIR)/userspace/tests/network_dns_transaction.o: tests/network_dns_transaction_test.cpp $(wildcard userspace/services/network/resolver/*.hpp) $(BUILD_DIR)/userspace/flags
	@mkdir -p "$(@D)"
	$(CXX) $(USER_FLAGS) -Iuserspace/include -Iinclude -I. -MMD -MP -c "$<" -o "$@"
-include $(BUILD_DIR)/userspace/tests/network_dns_transaction.d

$(BUILD_DIR)/userspace/tests/network_dns_answer.o: tests/network_dns_answer_test.cpp $(wildcard userspace/services/network/resolver/*.hpp) $(BUILD_DIR)/userspace/flags
	@mkdir -p "$(@D)"
	$(CXX) $(USER_FLAGS) -Iuserspace/include -Iinclude -I. -MMD -MP -c "$<" -o "$@"
-include $(BUILD_DIR)/userspace/tests/network_dns_answer.d

$(BUILD_DIR)/userspace/tests/network_dns_pending.o: tests/network_dns_pending_test.cpp $(wildcard userspace/services/network/resolver/*.hpp) $(BUILD_DIR)/userspace/flags
	@mkdir -p "$(@D)"
	$(CXX) $(USER_FLAGS) -Iuserspace/include -Iinclude -I. -MMD -MP -c "$<" -o "$@"
-include $(BUILD_DIR)/userspace/tests/network_dns_pending.d

$(BUILD_DIR)/userspace/tests/network_dns_socket.o: tests/network_dns_socket_test.cpp $(wildcard userspace/services/network/resolver/*.hpp) $(BUILD_DIR)/userspace/flags
	@mkdir -p "$(@D)"
	$(CXX) $(USER_FLAGS) -Iuserspace/include -Iinclude -I. -MMD -MP -c "$<" -o "$@"
-include $(BUILD_DIR)/userspace/tests/network_dns_socket.d

$(BUILD_DIR)/userspace/tests/network_dns_owner.o: tests/network_dns_owner_test.cpp tests/support/network_dns_fixture.hpp $(wildcard userspace/services/network/resolver/*.hpp) $(BUILD_DIR)/userspace/flags
	@mkdir -p "$(@D)"
	$(CXX) $(USER_FLAGS) -Iuserspace/include -Iinclude -I. -MMD -MP -c "$<" -o "$@"
-include $(BUILD_DIR)/userspace/tests/network_dns_owner.d

# Relink when the implementation of compiler-managed links changes.
$(USER_ELFS) $(addprefix $(BUILD_DIR)/userspace/,disk-static.elf disk-dynamic.elf libdisk.so getfacl.elf setfacl.elf privileged-static.elf privileged-dynamic.elf root-demo.elf): mk/lto.mk tools/lto_link.py

$(BUILD_DIR)/userspace/tests/network_dns_service.o: tests/network_dns_service_test.cpp tests/support/network_dns_fixture.hpp include/tunix/resolver.h $(wildcard userspace/services/network/resolver/*.hpp) $(BUILD_DIR)/userspace/flags
	@mkdir -p "$(@D)"
	$(CXX) $(USER_FLAGS) -Iuserspace/include -Iinclude -I. -MMD -MP -c "$<" -o "$@"
-include $(BUILD_DIR)/userspace/tests/network_dns_service.d

$(BUILD_DIR)/userspace/tests/network_dns_domains.o: tests/network_dns_domains_test.cpp userspace/services/network/resolver/domains.hpp userspace/services/network/resolver/name.hpp $(BUILD_DIR)/userspace/flags
	@mkdir -p "$(@D)"
	$(CXX) $(USER_FLAGS) -Iuserspace/include -Iinclude -I. -MMD -MP -c "$<" -o "$@"
-include $(BUILD_DIR)/userspace/tests/network_dns_domains.d

$(BUILD_DIR)/userspace/tests/network_dhcp4.o: tests/network_dhcp4_test.cpp $(wildcard userspace/services/network/autoconf/dhcp4_*.hpp) $(BUILD_DIR)/userspace/flags
	@mkdir -p "$(@D)"
	$(CXX) $(USER_FLAGS) -Iuserspace/include -Iinclude -I. -MMD -MP -c "$<" -o "$@"
-include $(BUILD_DIR)/userspace/tests/network_dhcp4.d

$(BUILD_DIR)/userspace/tests/network_ipv6.o: tests/network_ipv6_test.cpp $(wildcard userspace/services/network/ipv6/*.hpp) $(wildcard userspace/services/network/autoconf/dhcp6*.hpp) $(BUILD_DIR)/userspace/flags
	@mkdir -p "$(@D)"
	$(CXX) $(USER_FLAGS) -Iuserspace/include -Iinclude -I. -MMD -MP -c "$<" -o "$@"
-include $(BUILD_DIR)/userspace/tests/network_ipv6.d

$(BUILD_DIR)/userspace/tests/network_dhcp6.o: tests/network_dhcp6_test.cpp $(wildcard userspace/services/network/ipv6/*.hpp) $(wildcard userspace/services/network/autoconf/dhcp6*.hpp) $(BUILD_DIR)/userspace/flags
	@mkdir -p "$(@D)"
	$(CXX) $(USER_FLAGS) -Iuserspace/include -Iinclude -I. -MMD -MP -c "$<" -o "$@"
-include $(BUILD_DIR)/userspace/tests/network_dhcp6.d

-include $(BUILD_DIR)/userspace/tests/libc_itimer.d

-include $(BUILD_DIR)/userspace/tools/displayctl.d $(BUILD_DIR)/userspace/tools/workload.d $(BUILD_DIR)/userspace/tools/confine.d
-include $(BUILD_DIR)/userspace/tools/mount.d
-include $(BUILD_DIR)/userspace/tools/fscheck.d

-include $(BUILD_DIR)/userspace/tests/mount_control.d

# Password hashing is an upstream native library, separate from kernel crypto.
# The SDK contains libc/loader only, so this dependency cannot recurse through
# the service image that eventually embeds the archive.
USER_CRYPT_ARCHIVE := $(BUILD_DIR)/packages/libcrypt-dev/root/usr/lib/libcrypt.a
USER_CRYPT_HEADER := $(BUILD_DIR)/packages/libcrypt-dev/root/usr/include/crypt.h
$(USER_CRYPT_ARCHIVE) $(USER_CRYPT_HEADER) &: sdk ports/libxcrypt/package.json $(wildcard ports/libxcrypt/patches/*)
	+$(PYTHON) tools/ports.py resolve $(TPKG_SELECTION_FLAGS) --port libxcrypt --build-dir "$(BUILD_DIR)" --sdk "$(SDK_DIR)"

$(BUILD_DIR)/userspace/services/user/password.o: $(USER_CRYPT_HEADER)
$(BUILD_DIR)/userspace/services/user/password.o: private USER_FLAGS += -isystem $(BUILD_DIR)/packages/libcrypt-dev/root/usr/include
-include $(BUILD_DIR)/userspace/services/user/password.d

ifeq ($(SELF_TESTS),1)
ifneq ($(DIAGNOSTIC_BOOT),1)
$(BUILD_DIR)/userspace/init.elf: $(BUILD_DIR)/userspace/tests/user_password.o $(BUILD_DIR)/userspace/services/user/password.o $(USER_CRYPT_ARCHIVE)
$(BUILD_DIR)/userspace/init.elf: private USER_EXTRA_LIBRARIES += $(USER_CRYPT_ARCHIVE)
endif
endif
-include $(BUILD_DIR)/userspace/tests/user_password.d

ifneq ($(DIAGNOSTIC_BOOT),1)
$(BUILD_DIR)/userspace/init.elf: $(BUILD_DIR)/userspace/tests/login.o
endif
-include $(BUILD_DIR)/userspace/tests/login.d

USER_ACCOUNT_OBJECTS := $(addprefix $(BUILD_DIR)/userspace/services/user/,main.o runtime.o account_exec.o settings.o time_settings.o config.o home.o database.o store.o password.o auth.o sessions.o ssh_keys.o) $(USER_SHA256)
$(BUILD_DIR)/userspace/services/user/sha256_ni.o: kernel/arch/x86_64/sha256_ni.S mk/userspace.mk
	@mkdir -p "$(@D)"
	$(CC) -m64 -g -DTUNIX_SHA256_USER -c "$<" -o "$@"
$(BUILD_DIR)/userspace/services/user/sha256.o: private USER_FLAGS += -DTUNIX_SHA256_USER
$(BUILD_DIR)/userspace/services/user/sha256.o: kernel/crypto/sha256.cpp $(BUILD_DIR)/userspace/flags mk/userspace.mk
	@mkdir -p "$(@D)"
	$(CXX) -Iuserspace/include -Iinclude $(USER_FLAGS) -MMD -MP -c "$<" -o "$@"
$(BUILD_DIR)/userspace/user-srv.elf: $(USER_ACCOUNT_OBJECTS) $(USER_COMMON) $(USER_CRYPT_ARCHIVE)
	+$(USER_LD) -z shstk -pie --no-dynamic-linker -z now -z relro --gc-sections -o "$@" $(filter %.o,$^) $(USER_CRYPT_ARCHIVE)
-include $(USER_ACCOUNT_OBJECTS:.o=.d) $(BUILD_DIR)/userspace/services/user/client.d

ifneq ($(DIAGNOSTIC_BOOT),1)
$(BUILD_DIR)/userspace/init.elf: $(BUILD_DIR)/userspace/tests/user_service.o $(BUILD_DIR)/userspace/services/user/client.o
endif
-include $(BUILD_DIR)/userspace/tests/user_service.d

$(BUILD_DIR)/userspace/login.elf: $(BUILD_DIR)/userspace/services/user/prompt.o $(BUILD_DIR)/userspace/services/user/account_pty.o
-include $(BUILD_DIR)/userspace/services/user/account_pty.d
$(BUILD_DIR)/userspace/login.elf: $(BUILD_DIR)/userspace/services/user/login.o $(BUILD_DIR)/userspace/services/user/client.o $(USER_COMMON)
	+$(USER_LD) -z shstk -pie --no-dynamic-linker -z now -z relro --gc-sections -o "$@" $(filter %.o,$^)
-include $(BUILD_DIR)/userspace/services/user/login.d

ifneq ($(DIAGNOSTIC_BOOT),1)
$(BUILD_DIR)/userspace/init.elf: $(BUILD_DIR)/userspace/init/login.o
$(BUILD_DIR)/userspace/init.elf: $(BUILD_DIR)/userspace/init/shutdown.o
endif
-include $(BUILD_DIR)/userspace/init/login.d
-include $(BUILD_DIR)/userspace/init/shutdown.d

-include $(BUILD_DIR)/userspace/services/user/prompt.d $(BUILD_DIR)/userspace/tools/user_admin.d

$(BUILD_DIR)/tests/user_auth_test $(BUILD_DIR)/tests/user_password_test: $(USER_CRYPT_HEADER)

USER_STORAGE_OBJECTS := $(addprefix $(BUILD_DIR)/userspace/services/storage/,main.o runtime.o policy.o)
$(BUILD_DIR)/userspace/storage-srv.elf: $(USER_STORAGE_OBJECTS) $(BUILD_DIR)/userspace/services/user/client.o $(USER_COMMON)
	+$(USER_LD) -z shstk -pie --no-dynamic-linker -z now -z relro --gc-sections -o "$@" $(filter %.o,$^)
-include $(USER_STORAGE_OBJECTS:.o=.d)

$(BUILD_DIR)/userspace/init.elf: $(BUILD_DIR)/userspace/init/storage.o
-include $(BUILD_DIR)/userspace/init/storage.d

$(BUILD_DIR)/kernel/arch/x86_64/user_images.o: data/pci/pci.ids

$(BUILD_DIR)/userspace/services/display/virtio/main.o: USER_EXTRA_CPPFLAGS += -DTUNIX_TEST_DISPLAY_TIMINGS=$(if $(filter 1,$(GPU_CONSOLE_TEST)),1,0) -DTUNIX_TEST_RETAIN_FRONT=$(if $(filter 1,$(DISPLAY_TEST_RETAIN_FRONT)),1,0)
# The reference guest replaces the signed driver and its exact SDK profile.
# Reuse PCI ownership and reset on a 2D-only device, without any device-specific
# userspace headers, GPU commands, display endpoint or client DMA mappings.
ifeq ($(RENDER_REFERENCE_TEST),1)
CPPFLAGS += -DTUNIX_RENDER_REFERENCE_TEST=1
GPU_DRIVER_UNIT := tests/linear-render
GPU_DRIVER_PROFILE := render
$(BUILD_DIR)/userspace/tests/linear-render.o: tests/driver-sdk/linear-render.cpp $(BUILD_DIR)/userspace/flags mk/userspace.mk
	@mkdir -p "$(@D)"
	$(CXX) $(USER_FLAGS) -Iuserspace/include -Iinclude -Idata/driver-sdk/include -MMD -MP -c "$<" -o "$@"
-include $(BUILD_DIR)/userspace/tests/linear-render.d
else
GPU_DRIVER_UNIT := services/display/virtio/main
GPU_DRIVER_PROFILE := virtio-gpu
endif
$(BUILD_DIR)/userspace/virtio-gpu-drv.elf: $(BUILD_DIR)/userspace/$(GPU_DRIVER_UNIT).o $(USER_COMMON)
	+$(USER_LD) -z shstk -pie --no-dynamic-linker -z now -z relro --gc-sections -o "$@" $(filter %.o,$^)
-include $(BUILD_DIR)/userspace/services/display/virtio/main.d

$(BUILD_DIR)/userspace/init/main.o $(BUILD_DIR)/userspace/services/display/policy/main.o: USER_EXTRA_CPPFLAGS += -DTUNIX_WAYLAND_OUTPUT_TEST=$(or $(filter 1 2 3 4,$(WAYLAND_OUTPUT_TEST)),0) -DTUNIX_MESA_PRESENT_TEST=$(if $(filter 1,$(MESA_PRESENT_TEST)),1,0) -DTUNIX_GPU_CONSOLE_TEST=$(if $(filter 1,$(GPU_CONSOLE_TEST)),1,0) -DTUNIX_GPU_SESSION_TEST=$(if $(filter 1,$(GPU_SESSION_TEST)),1,0)

TERMINAL_FONT_SIZE ?= 13
$(BUILD_DIR)/userspace/terminal-srv.elf: $(BUILD_DIR)/userspace/services/terminal/font.o
$(BUILD_DIR)/fonts/selected-size: FORCE
	@mkdir -p "$(@D)"
	@echo "$(TERMINAL_FONT_SIZE)" | cmp -s - "$@" || echo "$(TERMINAL_FONT_SIZE)" > "$@"

$(BUILD_DIR)/userspace/services/terminal/font.o: userspace/services/terminal/font.S $(BUILD_DIR)/fonts/fira-$(TERMINAL_FONT_SIZE).strike $(BUILD_DIR)/fonts/selected-size third_party/fira-code/LICENSE
	@mkdir -p "$(@D)"
	$(CC) -c -DTUNIX_FONT_STRIKE='"$(abspath $(word 2,$^))"' "$<" -o "$@"

$(BUILD_DIR)/userspace/services/terminal/main.o: USER_EXTRA_CPPFLAGS += -DTUNIX_GPU_CONSOLE_TEST=$(if $(filter 1,$(GPU_CONSOLE_TEST)),1,0)

# The same retained ELF note is linked by the SDK and the in-tree driver build.
DRIVER_CONTRACT_DIR := $(BUILD_DIR)/generated/driver-contract
.PHONY: driver-contract
driver-contract:
	$(PYTHON) tools/driver_sdk.py --api "$(TUNIX_BASE_VERSION)" --output "$(DRIVER_CONTRACT_DIR)"
$(DRIVER_CONTRACT_DIR)/%.S: driver-contract
	@test -f "$@"
$(DRIVER_CONTRACT_DIR)/%.o: $(DRIVER_CONTRACT_DIR)/%.S
	$(CC) -c "$<" -o "$@"
.PRECIOUS: $(DRIVER_CONTRACT_DIR)/%.S
$(BUILD_DIR)/userspace/edu-drv.elf: $(DRIVER_CONTRACT_DIR)/edu.o
$(BUILD_DIR)/userspace/e1000e-drv.elf: $(DRIVER_CONTRACT_DIR)/e1000e.o
$(BUILD_DIR)/userspace/virtio-net-drv.elf: $(DRIVER_CONTRACT_DIR)/virtio-net.o
$(BUILD_DIR)/userspace/rtl8169-drv.elf: $(DRIVER_CONTRACT_DIR)/rtl8169.o
$(BUILD_DIR)/userspace/virtio-gpu-drv.elf: $(DRIVER_CONTRACT_DIR)/$(GPU_DRIVER_PROFILE).o
$(BUILD_DIR)/userspace/drivers/intel-gpu/test-profile: FORCE
	@mkdir -p "$(@D)"
	@printf '%s\n' '$(if $(filter 1,$(INTEL_DISPLAY_TEST)),1,0)' > "$@.tmp"
	@cmp -s "$@.tmp" "$@" || cp "$@.tmp" "$@"
$(BUILD_DIR)/userspace/drivers/intel-gpu/main.o: $(BUILD_DIR)/userspace/drivers/intel-gpu/test-profile
$(BUILD_DIR)/userspace/drivers/intel-gpu/main.o: private USER_EXTRA_CPPFLAGS += -DTUNIX_INTEL_DISPLAY_TEST=$(if $(filter 1,$(INTEL_DISPLAY_TEST)),1,0)
$(BUILD_DIR)/userspace/intel-gpu-drv.elf: $(BUILD_DIR)/userspace/drivers/intel-gpu/main.o $(USER_COMMON) $(DRIVER_CONTRACT_DIR)/intel-gpu.o
	+$(USER_LD) -z shstk -pie --no-dynamic-linker -z now -z relro --gc-sections -o "$@" $(filter %.o,$^)
-include $(BUILD_DIR)/userspace/drivers/intel-gpu/main.d

DRIVER_TRUST_DIR := $(BUILD_DIR)/driver-trust
.PHONY: force-driver-trust
$(DRIVER_TRUST_DIR)/release.der: tools/driver_trust.py force-driver-trust
	$(PYTHON) tools/driver_trust.py "$(DRIVER_TRUST_DIR)" $(if $(DRIVER_RELEASE_PUBLIC_KEY),--public "$(DRIVER_RELEASE_PUBLIC_KEY)") $(if $(filter 1,$(TUNIX_RELEASE)),--release)
$(BUILD_DIR)/kernel/arch/x86_64/user_images.o: $(DRIVER_TRUST_DIR)/release.der
$(BUILD_DIR)/kernel/arch/x86_64/user_images.o: private CPPFLAGS += -DTUNIX_DRIVER_TRUST='"$(abspath $(DRIVER_TRUST_DIR)/release.der)"'

# Exercise the public shared device library with the normal ELF loader.
$(BUILD_DIR)/userspace/device-check.elf: $(BUILD_DIR)/userspace/tests/device_manager.o \
    $(BUILD_DIR)/userspace/libc/entry.o $(BUILD_DIR)/userspace/libtunix-device.so.1 $(BUILD_DIR)/userspace/libc.so.1
	+$(USER_LD) -z shstk -pie --hash-style=sysv -z now -z relro --dynamic-linker /lib/ld-tunix.so \
	  --gc-sections -o "$@" $(filter %.o,$^) -L$(BUILD_DIR)/userspace -l:libtunix-device.so.1 -l:libc.so.1
-include $(BUILD_DIR)/userspace/tests/device_manager.d
