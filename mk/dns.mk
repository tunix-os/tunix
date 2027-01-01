# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2027 Tunix contributors

DNS_PORTS := libunbound-tunix-dev libcurl4-openssl-dev
DNS_DIR := $(BUILD_DIR)/dns-libs
DNS_SELECTION := $(DNS_DIR)/selection
DNS_USR := $(DNS_DIR)/ports-root/usr

# Minimal bootstrap images have no CA store. Keep a private package view
# for disk builds so the signed, static services never search the userland
# overlay for a TLS library or validator.
ifeq ($(ROOT_DISK),1)
SERVICE_IMAGES += doh:doh-srv
DNS_BASE := libssl.a libcrypto.a libm.a
DNS_CHECK := $(addprefix $(DNS_USR)/lib/,libunbound.a libexpat.a $(DNS_BASE))
DNS_HTTP := $(addprefix $(DNS_USR)/lib/,libcurl.a libnghttp2.a libz.a $(DNS_BASE))
DNS_OBJECT := $(BUILD_DIR)/userspace/services/network/resolver/secure.o
DOH_OBJECT := $(BUILD_DIR)/userspace/services/doh/main.o

# Exact replay and ordinary builds link from the same staged paths. Only
# change the stamp when the package selection or inventory changes. Repeated
# staging recreates files and their mtimes alone must not force an LTO link.
$(DNS_SELECTION): sdk mk/dns.mk
ifeq ($(strip $(DNS_LIBS_LOCK)),)
	+$(PYTHON) tools/ports.py stage $(TPKG_SELECTION_FLAGS) $(foreach p,$(DNS_PORTS),--port $(p)) \
	  --build-dir "$(DNS_DIR)" --sdk "$(SDK_DIR)"
else
	$(PYTHON) tools/tpkg.py lock stage --build-dir "$(DNS_DIR)" --sdk "$(SDK_DIR)" "$(DNS_LIBS_LOCK)"
endif
	@$(PYTHON) -B tools/linked_notices.py "$(DNS_DIR)/ports-root" $(sort $(DNS_CHECK) $(DNS_HTTP)) > "$(DNS_DIR)/copyright.tmp"
	@mv "$(DNS_DIR)/copyright.tmp" "$(DNS_DIR)/copyright"
	@sha256sum "$(DNS_DIR)/ports-root/.tpkg-assembly.json" mk/dns.mk > "$@.tmp"
	@printf '%s\n' "$(abspath $(DNS_TRUST_DIR))" >> "$@.tmp"
	@cmp -s "$@.tmp" "$@" && rm "$@.tmp" || mv -f "$@.tmp" "$@"

$(DNS_OBJECT) $(DOH_OBJECT): $(DNS_SELECTION)
$(DNS_OBJECT) $(DOH_OBJECT): private USER_FLAGS += -isystem $(DNS_USR)/include
DNS_TRUST_DIR := userspace/services/network
$(DNS_OBJECT): $(DNS_TRUST_DIR)/resolver/anchors.hpp
$(DNS_OBJECT): private USER_FLAGS += -I$(DNS_TRUST_DIR)
$(BUILD_DIR)/userspace/services/network/main.o: private USER_EXTRA_CPPFLAGS += -DTUNIX_DNS_SECURITY=1
# GCC reports upstream OpenSSL -Wmaybe-uninitialized warnings at LTO link
# time. Keep Tunix -Werror on every compile and on unrelated diagnostics.
$(addprefix $(BUILD_DIR)/userspace/,network-srv.elf doh-srv.elf): private CXX += -Wno-error=maybe-uninitialized
$(BUILD_DIR)/userspace/network-srv.elf: $(DNS_OBJECT) $(BUILD_DIR)/userspace/services/supervisor.o
$(BUILD_DIR)/userspace/doh-srv.elf: $(DOH_OBJECT) $(USER_COMMON)
	+$(USER_LD) -z shstk -pie --no-dynamic-linker -z now -z relro --gc-sections --strip-debug \
	  -o "$@" $(filter %.o,$^) --start-group $(DNS_HTTP) --end-group
$(BUILD_DIR)/kernel/arch/x86_64/user_images.o: private CPPFLAGS += \
  -DTUNIX_DOH_ELF='"$(abspath $(BUILD_DIR)/userspace/doh-srv.elf)"' \
  -DTUNIX_DOH_RECORD='"$(abspath $(BUILD_DIR)/service-signing/doh.record)"'
-include $(DNS_OBJECT:.o=.d) $(DOH_OBJECT:.o=.d)
endif

# Never sign a test anchor into the normal system build directory.
DNS_TEST_DIR ?= $(abspath $(BUILD_DIR)/dns-qualification)
.PHONY: test-dns-protected test-dns-protected-uefi
test-dns-protected test-dns-protected-uefi: check-qemu
	$(PYTHON) -B tools/secure_dns_test.py "$(DNS_TEST_DIR)" --prepare
	+$(MAKE) $(if $(filter %-uefi,$@),disk-uefi,disk) root-programs check-gpr \
	  BUILD_DIR="$(DNS_TEST_DIR)" DNS_TRUST_DIR="$(DNS_TEST_DIR)/fixture" \
	  ROOT_DISK=1 ROOT_TRANSPORT=ahci ROOT_BOOT_TEST=1 BUSYBOX=1 BASH=0 \
	  LTO_DEFAULT=1 SELF_TESTS=0 SCHED_DEBUG=0
	$(PYTHON) -B tools/secure_dns_test.py "$(DNS_TEST_DIR)" --vendor "$(IOMMU_TEST_VENDOR)" \
	  $(if $(filter %-uefi,$@),--uefi)

# This opt-in target contacts an external resolver with production trust.
.PHONY: test-dns-protected-live
test-dns-protected-live: check-qemu
	+$(MAKE) disk root-programs check-gpr BUILD_DIR="$(DNS_TEST_DIR)/live" \
	  ROOT_DISK=1 ROOT_TRANSPORT=ahci ROOT_BOOT_TEST=1 BUSYBOX=1 BASH=0 \
	  LTO_DEFAULT=1 SELF_TESTS=0 SCHED_DEBUG=0
	$(PYTHON) -B tools/secure_dns_test.py "$(DNS_TEST_DIR)/live" --vendor "$(IOMMU_TEST_VENDOR)" --live
