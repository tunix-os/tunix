# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

# Firefox is a separate, optional cross build.
FIREFOX_DIR ?= $(abspath $(BUILD_DIR)/firefox)

.PHONY: firefox-vm
firefox-vm:
	+$(MAKE) disk disk-uefi root-programs check-gpr sdk BUILD_DIR="$(FIREFOX_DIR)/vm" \
	  ROOT_DISK=1 ROOT_TRANSPORT=ahci ROOT_BOOT_TEST=1 BUSYBOX=1 BASH=0 \
	  SELF_TESTS=0 SCHED_DEBUG=0 USER_LTO=1 KERNEL_LTO=1

# Only a cache miss requires the native Rust slot and Mozilla's host tools.
# Self-contained host tool installations may live under FIREFOX_HOST.
FIREFOX_HOST ?= $(FIREFOX_DIR)/host
FIREFOX_ENV = PATH="$(FIREFOX_HOST)/bin:$(FIREFOX_HOST)/usr/bin:$$PATH" \
  RUST_CROSS_DIR="$(abspath $(or $(RUST_CROSS_DIR),build/rust))"
.PHONY: firefox
firefox:
	+$(FIREFOX_ENV) $(MAKE) ports-stage BUILD_DIR="$(FIREFOX_DIR)/esr" \
	  LTO_DEFAULT=1 SELF_TESTS=0 SCHED_DEBUG=0 PORTS=firefox-esr
	$(PYTHON) -B tools/firefox/verify.py "$(FIREFOX_DIR)/esr/ports-root"

# Keep browser builds opt-in. Tests can run entirely from matching .tpkg
# files. Only the test image needs SpiderMonkey's shell and the SDK headers.
FIREFOX_CPUS ?= 4
FIREFOX_SUITE ?= all
FIREFOX_SOURCE ?=
FIREFOX_RENDERER ?= egl
FIREFOX_VENDOR ?= $(IOMMU_TEST_VENDOR)
FIREFOX_TEST_PORTS = firefox-esr-tests libpng-dev libssl-dev
FIREFOX_QUALIFY = $(PYTHON) -B tools/firefox/qualify.py "$(FIREFOX_DIR)"

.PHONY: test-firefox test-firefox-uefi test-firefox-desktop test-firefox-audio test-firefox-webgl benchmark-firefox
test-firefox test-firefox-uefi benchmark-firefox: check-qemu
	+$(FIREFOX_ENV) $(MAKE) firefox-vm
	+$(FIREFOX_ENV) $(MAKE) ports-stage BUILD_DIR="$(FIREFOX_DIR)/vm" \
	  SELF_TESTS=0 SCHED_DEBUG=0 USER_LTO=1 KERNEL_LTO=1 PORTS="$(FIREFOX_TEST_PORTS)"
	$(FIREFOX_QUALIFY) $(if $(filter benchmark-firefox,$@),benchmark,$(FIREFOX_SUITE)) \
	  $(if $(FIREFOX_SOURCE),--source "$(FIREFOX_SOURCE)") \
	  --vendor "$(FIREFOX_VENDOR)" --cpus "$(FIREFOX_CPUS)" $(if $(filter %-uefi,$@),--uefi)

test-firefox-webgl: FIREFOX_RENDERER = egl
test-firefox-audio: FIREFOX_RENDERER = pixman
test-firefox-desktop test-firefox-audio test-firefox-webgl: check-qemu
	+$(FIREFOX_ENV) $(MAKE) tvvt-native-images LTO_DEFAULT=1 TVVT_NATIVE_PANEL=quickshell TVVT_NATIVE_ROOT_SIZE_MB=2048 \
	  TVVT_NATIVE_DIR="$(FIREFOX_DIR)/$(FIREFOX_RENDERER)" TVVT_NATIVE_RENDERER="$(FIREFOX_RENDERER)" \
	  TVVT_NATIVE_EXTRA_PORTS="$(FIREFOX_TEST_PORTS)"
	$(FIREFOX_QUALIFY) $(if $(filter test-firefox-webgl,$@),webgl $(if $(FIREFOX_SOURCE),--source "$(FIREFOX_SOURCE)"),$(if $(filter test-firefox-audio,$@),audio,desktop)) \
	  --vendor "$(FIREFOX_VENDOR)" --renderer "$(FIREFOX_RENDERER)"
