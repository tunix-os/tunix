# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

# Development versions identify the source commit. Release builders opt in
# explicitly after selecting the release source tree.
TUNIX_RELEASE ?= 0
ifneq ($(TUNIX_RELEASE),0)
ifneq ($(TUNIX_RELEASE),1)
$(error TUNIX_RELEASE must be 0 or 1)
endif
endif
TUNIX_BASE_VERSION := 0.0.1
TUNIX_COMMIT := $(shell git rev-parse --short=12 HEAD 2>/dev/null)
TUNIX_BUILD_VERSION := $(TUNIX_BASE_VERSION)$(if $(filter 0,$(TUNIX_RELEASE)),-$(or $(TUNIX_COMMIT),unknown))
VERSION_HEADER := $(BUILD_DIR)/generated/tunix_build_version.h

.PHONY: force-tunix-version
$(VERSION_HEADER): force-tunix-version
	@mkdir -p "$(@D)"
	@printf '%s\n' '#pragma once' '#define TUNIX_BUILD_VERSION "$(TUNIX_BUILD_VERSION)"' \
	  '#define TUNIX_BASE_VERSION "$(TUNIX_BASE_VERSION)"' > "$@.tmp"
	@cmp -s "$@.tmp" "$@" && unlink "$@.tmp" || mv -f "$@.tmp" "$@"

VERSION_OBJECTS := $(addprefix $(BUILD_DIR)/,kernel/sys/syscall.o kernel/sys/linux_x86_64.o kernel/mm/memory.o \
  $(addprefix userspace/drivers/,intel-gpu/main.o usb-audio/main.o hda/main.o virtio-snd/main.o) \
  $(addprefix userspace/services/,terminal/main.o input/main.o network/main.o doh/main.o \
    audio/main.o stream/main.o compat/main.o user/main.o storage/main.o device/main.o display/policy/main.o display/virtio/main.o nic/e1000e.o nic/virtio-net.o nic/rtl8169.o edu/main.o))
$(VERSION_OBJECTS): $(VERSION_HEADER)
$(filter $(BUILD_DIR)/kernel/%,$(VERSION_OBJECTS)): private CPPFLAGS += -I$(BUILD_DIR)/generated
$(filter $(BUILD_DIR)/userspace/%,$(VERSION_OBJECTS)): private USER_FLAGS += -I$(BUILD_DIR)/generated

.PHONY: tunix-version
tunix-version:
	@printf '%s\n' '$(TUNIX_BUILD_VERSION)'
