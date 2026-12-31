# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors
#
# Loaded as a second makefile by the isolated network experiment only.
# Limit instrumentation to the two worker translation units. Keep the
# service launch, signing, recovery and kernel build rules unchanged.
workers := $(BUILD_DIR)/userspace/services
objects := $(workers)/network/main.o $(workers)/nic/virtio-net.o
programs := $(BUILD_DIR)/userspace/network-srv.elf $(BUILD_DIR)/userspace/virtio-net-drv.elf
feedback := -fprofile-prefix-path=$(abspath $(BUILD_DIR)/userspace)
ifeq ($(OPT_PHASE),generate)
gcov := $(shell "$(TUNIX_CROSS_CC)" -print-file-name=libgcov.a)
ifeq ($(wildcard $(gcov)),)
$(error Training requires a matching Tunix cross compiler and libgcov)
endif
# The normal service compiler emits the counters. The target archive
# implements the writer, so both sides must agree on GCC's private format.
ifneq ($(shell $(CXX) -dumpfullversion),$(shell "$(TUNIX_CROSS_CC)" -dumpfullversion))
$(error Service compiler and target libgcov versions differ)
endif
feedback += -fprofile-generate=/tmp/tunix-pgo/%p -fprofile-update=atomic
$(programs): private USER_LD += --wrap=fopen --push-state --whole-archive $(gcov) --pop-state
$(BUILD_DIR)/userspace/network-srv.elf: $(workers)/network/main.profile.o
$(BUILD_DIR)/userspace/virtio-net-drv.elf: $(workers)/nic/virtio-net.profile.o
$(workers)/%.profile.o: tests/optimization/service-output.c
	@mkdir -p "$(@D)"
	"$(TUNIX_CROSS_CC)" -Iuserspace/include -Iinclude -DGCOV_UNIT='"$(subst /,#,services/$*).gcda"' \
	  -fPIC -ffreestanding -fno-lto -O2 -Wall -Wextra -Werror -c "$<" -o "$@"
else ifeq ($(OPT_PHASE),use)
feedback += -fprofile-use=$(abspath $(OPT_COUNTERS)) -fprofile-partial-training \
            -fprofile-correction -Werror=missing-profile -Werror=coverage-mismatch
else ifeq ($(OPT_PHASE),baseline)
feedback :=
else
$(error Set OPT_PHASE via benchmark-pgo-network)
endif

# The normal flags stamp intentionally excludes these private settings.
$(objects): private USER_FLAGS += $(feedback)
$(objects): $(workers)/profile-flags
$(workers)/profile-flags: FORCE
	@mkdir -p "$(@D)"
	@echo '$(feedback)' >"$@.tmp"
	@if cmp -s "$@" "$@.tmp"; then rm "$@.tmp"; else mv "$@.tmp" "$@"; fi
