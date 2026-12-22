# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

# Full GCC LTO is an execution-profile choice, independent for the two domains.
# Explicit 0/1 overrides also allow instrumented LTO qualification builds.
LTO_DEFAULT ?= $(if $(and $(filter 1,$(PERF_TESTS)),$(filter 0,$(SELF_TESTS)),$(filter 0,$(SCHED_DEBUG)),$(if $(filter debug debug-uefi,$(MAKECMDGOALS)),,yes)),1,0)
ifeq ($(and $(filter 1,$(words $(LTO_DEFAULT))),$(filter $(LTO_DEFAULT),0 1)),)
$(error LTO_DEFAULT must be 0 or 1)
endif
USER_LTO ?= auto
KERNEL_LTO ?= auto
$(foreach option,USER_LTO KERNEL_LTO,$(if $(and $(filter 1,$(words $($(option)))),$(filter $($(option)),auto 0 1)),,$(error $(option) must be auto, 0 or 1)))
USER_LTO_ENABLED := $(if $(filter auto,$(USER_LTO)),$(LTO_DEFAULT),$(USER_LTO))
KERNEL_LTO_ENABLED := $(if $(filter auto,$(KERNEL_LTO)),$(LTO_DEFAULT),$(KERNEL_LTO))
LTO_FLAGS := -flto -fno-fat-lto-objects
USER_RANLIB := $(if $(filter 1,$(USER_LTO_ENABLED)),$(CROSS)gcc-ranlib,$(CROSS)ranlib)
USER_AR := $(if $(filter 1,$(USER_LTO_ENABLED)),$(CROSS)gcc-ar,$(AR))
USER_LD = $(if $(filter 1,$(USER_LTO_ENABLED)),$(PYTHON) tools/lto_link.py --compiler "$(CXX)" --flags-file "$(BUILD_DIR)/userspace/flags" --,$(LD))
# The entire recovery image, including every embedded ELF's DWARF, remains
# resident in kernel rodata. Compress non-loadable debug sections before
# signing so recovery and installed copies still have identical identities.
USER_LD += $(if $(filter $@,$(USER_ELFS)),--compress-debug-sections=zlib)
KERNEL_LTO_FLAGS := $(if $(filter 1,$(KERNEL_LTO_ENABLED)),$(LTO_FLAGS),-fno-lto)

.PHONY: lto-info
lto-info:
	@printf 'userspace=%s kernel=%s\n' '$(USER_LTO_ENABLED)' '$(KERNEL_LTO_ENABLED)'
