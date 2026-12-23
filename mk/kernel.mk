# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

# Controller families may have nested directories. Keep
# architecture selection explicit; do not recursively build other architectures.
# Keep auto-dependencies valid when a fixture passes the build directory by
# absolute path and a developer later invokes Make with its relative spelling.
kernel_dep_target = -MT '$$(BUILD_DIR)/$(patsubst $(BUILD_DIR)/%,%,$@)'
kernel_subtree = $(wildcard $(1)/*.cpp) $(foreach d,$(wildcard $(1)/*/),$(call kernel_subtree,$(patsubst %/,%,$(d))))
KERNEL_CPP := $(sort $(wildcard kernel/*.cpp kernel/*/*.cpp kernel/arch/$(ARCH)/*.cpp) $(call kernel_subtree,kernel/drivers) $(call kernel_subtree,kernel/fs/userfs))
ifneq ($(SCHED_WORKLOAD_GROUPS),1)
KERNEL_CPP := $(filter-out kernel/proc/fair_hierarchy.cpp,$(KERNEL_CPP))
endif
ifneq ($(DIAGNOSTIC_BOOT),1)
KERNEL_CPP := $(filter-out kernel/diagnostic_replay.cpp,$(KERNEL_CPP))
endif
ifneq ($(filter 1,$(DIAGNOSTIC_BOOT) $(HARDWARE_SURVEY)),)
CPPFLAGS += -DTUNIX_DIAGNOSTIC_BUILD='"$(shell git describe --always --dirty 2>/dev/null || printf unknown)"'
endif
ifeq ($(PCI_INTX_TEST),0)
KERNEL_CPP := $(filter-out kernel/tests/pci_intx.cpp,$(KERNEL_CPP))
endif
ifeq ($(ACPI_RUNTIME_TEST),0)
KERNEL_CPP := $(filter-out kernel/tests/acpi_runtime.cpp,$(KERNEL_CPP))
endif

# Keep diagnostic code out of production images at source selection time.
# Linker garbage collection additionally removes unused helpers and assembly.
ifeq ($(SHA256_BENCHMARK),1)
CPPFLAGS += -DTUNIX_SHA256_BENCHMARK=1
endif
ifeq ($(PERF_TESTS),0)
KERNEL_CPP := $(filter-out kernel/tests/performance.cpp,$(KERNEL_CPP))
endif
ifeq ($(SCHED_BENCHMARK),0)
KERNEL_CPP := $(filter-out kernel/tests/scheduler_perf.cpp,$(KERNEL_CPP))
endif
ifeq ($(SELF_TESTS),0)
KERNEL_CPP := $(filter-out kernel/tests/memory.cpp kernel/tests/memory_scaling.cpp kernel/tests/scheduler.cpp kernel/tests/xstate.cpp kernel/tests/foundations.cpp kernel/tests/hardware.cpp,$(KERNEL_CPP))
endif
KERNEL_ASM := $(sort $(wildcard kernel/arch/$(ARCH)/*.S))
KERNEL_OBJS := $(patsubst %.cpp,$(BUILD_DIR)/%.o,$(KERNEL_CPP)) \
  $(patsubst %.S,$(BUILD_DIR)/%.o,$(KERNEL_ASM))
GPR_OBJS := $(patsubst %.cpp,$(BUILD_DIR)/%.o,$(filter-out kernel/tests/xstate.cpp kernel/tests/scheduler.cpp kernel/crypto/chacha_simd.cpp,$(KERNEL_CPP)))
MONOCYPHER_OBJS := $(BUILD_DIR)/third_party/monocypher/monocypher.o $(BUILD_DIR)/third_party/monocypher/monocypher-ed25519.o
LZ4_OBJECT := $(BUILD_DIR)/third_party/lz4/lz4.o
KERNEL_OBJS += $(LZ4_OBJECT)
GPR_OBJS += $(LZ4_OBJECT)
LZ4_FLAGS := -Ithird_party/lz4 -DLZ4_FREESTANDING=1 -DLZ4_memcpy=__builtin_memcpy \
  -DLZ4_memmove=__builtin_memmove -DLZ4_memset=__builtin_memset
$(BUILD_DIR)/kernel/mm/compression.o: CPPFLAGS += $(LZ4_FLAGS)
$(LZ4_OBJECT): third_party/lz4/lz4.c third_party/lz4/lz4.h mk/kernel.mk $(BUILD_DIR)/kernel/flags
	@mkdir -p "$(@D)"
	$(CC) $(CPPFLAGS) $(COMMON_FLAGS) $(MODERN_GPR_FLAGS) $(KERNEL_LTO_FLAGS) $(LZ4_FLAGS) -mgeneral-regs-only -std=c11 -O2 -g -Wall -Wextra -Werror -ffunction-sections -fdata-sections -MMD -MP $(kernel_dep_target) -c "$<" -o "$@"

KERNEL_OBJS += $(MONOCYPHER_OBJS)
GPR_OBJS += $(MONOCYPHER_OBJS)
$(BUILD_DIR)/kernel/security/service_verify.o: CPPFLAGS += -Ithird_party/monocypher
$(BUILD_DIR)/third_party/monocypher/%.o: third_party/monocypher/%.c mk/kernel.mk $(BUILD_DIR)/kernel/flags
	@mkdir -p "$(@D)"
	$(CC) $(CPPFLAGS) $(COMMON_FLAGS) $(MODERN_GPR_FLAGS) $(KERNEL_LTO_FLAGS) -mgeneral-regs-only -std=c11 -O2 -g -Wall -Wextra -Werror -ffunction-sections -fdata-sections -MMD -MP $(kernel_dep_target) -c "$<" -o "$@"
# Discovery-only builds have no hardware event ownership. Full ACPI runtime
# is the default; ACPI_RUNTIME=0 retains the restricted discovery profile.
UACPI_FLAGS := -Ithird_party/uacpi/include \
  -DUACPI_NATIVE_MMIO -DUACPI_USE_BUILTIN_STRING \
  -DUACPI_DEFAULT_LOOP_TIMEOUT_SECONDS=1 -DUACPI_DEFAULT_MAX_CALL_STACK_DEPTH=64
ifeq ($(ACPI_HARDWARE),0)
UACPI_FLAGS += -DUACPI_REDUCED_HARDWARE
endif
ifeq ($(ACPI_NAMESPACE),1)
UACPI_OBJS := $(patsubst %.c,$(BUILD_DIR)/%.o,$(wildcard third_party/uacpi/source/*.c))
KERNEL_OBJS += $(UACPI_OBJS)
GPR_OBJS += $(UACPI_OBJS)
endif
$(BUILD_DIR)/kernel/firmware/pci_intx_resources.o $(BUILD_DIR)/kernel/firmware/pci_intx.o $(BUILD_DIR)/kernel/firmware/ec.o $(BUILD_DIR)/kernel/firmware/namespace.o $(BUILD_DIR)/kernel/firmware/acpi_work.o $(BUILD_DIR)/kernel/firmware/acpi_io.o $(BUILD_DIR)/kernel/firmware/acpi_events.o $(BUILD_DIR)/kernel/tests/acpi_runtime.o $(BUILD_DIR)/kernel/firmware/root_resources.o: CPPFLAGS += $(UACPI_FLAGS)
$(BUILD_DIR)/kernel/firmware/power.o $(BUILD_DIR)/kernel/firmware/acpi_memory_region.o: CPPFLAGS += $(UACPI_FLAGS)
$(BUILD_DIR)/third_party/uacpi/source/default_handlers.o: CPPFLAGS += -Duacpi_install_default_address_space_handlers=tunix_acpi_install_builtin_handlers -Duacpi_install_address_space_handler_with_flags=tunix_acpi_install_builtin_handler -Duacpi_kernel_map=tunix_acpi_map_registers -Duacpi_kernel_unmap=tunix_acpi_unmap_registers
$(BUILD_DIR)/third_party/uacpi/source/io.o: CPPFLAGS += -Duacpi_kernel_map=tunix_acpi_map_registers -Duacpi_kernel_unmap=tunix_acpi_unmap_registers
$(BUILD_DIR)/third_party/uacpi/%.o: third_party/uacpi/%.c mk/kernel.mk $(BUILD_DIR)/kernel/flags
	@mkdir -p "$(@D)"
	$(CC) $(CPPFLAGS) $(COMMON_FLAGS) $(MODERN_GPR_FLAGS) $(KERNEL_LTO_FLAGS) $(UACPI_FLAGS) -mgeneral-regs-only -std=c11 -O2 -g -Wall -Wextra -Werror -ffunction-sections -fdata-sections -MMD -MP $(kernel_dep_target) -c "$<" -o "$@"

# Resolve all GPR-only IR together, then audit actual generated machine code.
# The relocatable boundary retains externally referenced assembly/linker symbols.
ifeq ($(KERNEL_LTO_ENABLED),1)
KERNEL_LTO_INPUTS := $(filter-out $(BUILD_DIR)/kernel/arch/x86_64/cpu_policy.o,$(GPR_OBJS))
KERNEL_LTO_OBJECT := $(BUILD_DIR)/kernel/lto.o
KERNEL_LINK_OBJS := $(filter-out $(KERNEL_LTO_INPUTS),$(KERNEL_OBJS)) $(KERNEL_LTO_OBJECT)
GPR_OBJS := $(filter-out $(KERNEL_LTO_INPUTS),$(GPR_OBJS)) $(KERNEL_LTO_OBJECT)
$(KERNEL_LTO_OBJECT): $(KERNEL_LTO_INPUTS) $(BUILD_DIR)/kernel/flags
	+$(CXX) $(CXXFLAGS) $(MODERN_GPR_FLAGS) -mgeneral-regs-only -nostdlib -no-pie \
	  -flto=jobserver -flinker-output=nolto-rel -r -o "$@" $(KERNEL_LTO_INPUTS)
else
KERNEL_LINK_OBJS := $(KERNEL_OBJS)
endif

SHA256_LEAF := $(BUILD_DIR)/kernel/arch/$(ARCH)/sha256_ni.o
PATTERN_LEAF := $(BUILD_DIR)/kernel/arch/$(ARCH)/page_pattern.o
audit_gprs = $(PYTHON) tools/check_gpr.py --objdump "$(OBJDUMP)" --sha256-leaf "$(SHA256_LEAF)" \
  --pattern-leaf "$(PATTERN_LEAF)" $(GPR_OBJS)
.PHONY: check-gpr
check-gpr: $(GPR_OBJS) $(SHA256_LEAF) $(PATTERN_LEAF)
	$(audit_gprs)

.PHONY: kernel force-kernel-flags

# Reconsider effective flags on every invocation, but replace the stamp only
# when they changed. Switching build controls then invalidates dependent objects.
$(BUILD_DIR)/kernel/flags: force-kernel-flags
	@mkdir -p "$(@D)"
	@printf '%s\n' '$(CPPFLAGS) $(CXXFLAGS) $(MODERN_GPR_FLAGS) $(ASFLAGS) KERNEL_LTO=$(KERNEL_LTO_ENABLED)' > "$@.tmp"
	@cmp -s "$@.tmp" "$@" || cp "$@.tmp" "$@"
kernel: $(KERNEL_ELF)

# Keep linker relocation records only in the build tree. A compact table
# beyond the runtime image drives the fixed Multiboot stub on both boot paths.
kernel_link = $(LD) -m elf_x86_64 -nostdlib --gc-sections -T kernel/arch/$(ARCH)/linker.ld
$(KERNEL_ELF): $(KERNEL_LINK_OBJS) kernel/arch/$(ARCH)/linker.ld tools/check_gpr.py tools/kernel_relocs.py
	@mkdir -p "$(@D)"
	$(kernel_link) --emit-relocs -o "$@.reloc" $(KERNEL_LINK_OBJS)
	$(PYTHON) tools/kernel_relocs.py "$@.reloc" "$@.fixups.S"
	$(CC) -m64 -c -o "$@.fixups.o" "$@.fixups.S"
	$(kernel_link) -Map "$(BUILD_DIR)/kernel/tunix.map" -o "$@.tmp" $(KERNEL_LINK_OBJS) "$@.fixups.o"
	$(PYTHON) tools/kernel_relocs.py --verify "$@.reloc" "$@.tmp"
	mv "$@.tmp" "$@"
	rm "$@.reloc" "$@.fixups.S" "$@.fixups.o"
	$(GRUB_FILE) --is-x86-multiboot2 "$@"
ifeq ($(KERNEL_LTO_ENABLED),1)
	$(audit_gprs)
endif

# Production C++ and its entire hard-IRQ call chain never implicitly use SIMD.
# Explicit state tests are isolated SIMD code; their IRQ handlers opt in.
# ChaCha borrows full xstate in random.cpp. SHA-NI and the page scanner save only
# the XMM registers their assembly uses. All three dispatchers stay in the GPR audit.
$(BUILD_DIR)/kernel/crypto/sha256.o: private CPPFLAGS += -DTUNIX_SHA256_KERNEL
$(BUILD_DIR)/kernel/%.o: kernel/%.cpp mk/config.mk mk/kernel.mk $(BUILD_DIR)/kernel/flags
	@mkdir -p "$(@D)"
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $(if $(filter $@,$(KERNEL_LTO_INPUTS)),$(LTO_FLAGS),-fno-lto) $(if $(filter kernel/arch/x86_64/cpu_policy.cpp,$<),,$(MODERN_GPR_FLAGS)) $(if $(filter kernel/tests/xstate.cpp kernel/tests/scheduler.cpp kernel/crypto/chacha_simd.cpp,$<),,-mgeneral-regs-only) -MMD -MP $(kernel_dep_target) -c "$<" -o "$@"

$(BUILD_DIR)/kernel/%.o: kernel/%.S mk/config.mk mk/kernel.mk $(BUILD_DIR)/kernel/flags
	@mkdir -p "$(@D)"
	$(CC) $(CPPFLAGS) $(ASFLAGS) -MMD -MP $(kernel_dep_target) -c "$<" -o "$@"

-include $(KERNEL_OBJS:.o=.d)

$(DRIVER_CONTRACT_DIR)/catalog.inc: driver-contract
	@test -f "$@"
$(BUILD_DIR)/kernel/security/service_image.o: $(DRIVER_CONTRACT_DIR)/catalog.inc
$(BUILD_DIR)/kernel/security/service_image.o: private CPPFLAGS += -I$(DRIVER_CONTRACT_DIR)
$(BUILD_DIR)/kernel/security/disk_driver.o: $(DRIVER_CONTRACT_DIR)/catalog.inc
$(BUILD_DIR)/kernel/security/disk_driver.o: private CPPFLAGS += -I$(DRIVER_CONTRACT_DIR) -Ithird_party/monocypher
