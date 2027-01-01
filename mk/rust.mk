# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

# These tools have their own release bootstrap and cache. Never put a compiler
# bootstrap on the ordinary SDK, packages, root image or demo dependency path.
RUST_DIR ?= $(abspath $(BUILD_DIR)/rust)
RUST_INPUTS := $(RUST_DIR)/deps
RUST_PACKAGES ?= $(RUST_INPUTS)/packages
# Keep the outer build's saved products when demo/live-usb change BUILD_DIR.
export RUST_PRODUCTS ?= $(RUST_DIR)/packages
export RUST_CROSS_DIR ?= $(RUST_DIR)
export RUST_OFFLINE
RUST_JOBS = $(patsubst -j%,%,$(filter -j%,$(MAKEFLAGS)))
RUST_GUEST_JOBS ?=
RUST_OFFLINE ?= 0
RUST_VM_FLAGS = ROOT_DISK=1 ROOT_TRANSPORT=ahci ROOT_BOOT_TEST=1 BUSYBOX=1 BASH=0 SELF_TESTS=0 SCHED_DEBUG=0
RUST_BUILD = RUST_OFFLINE="$(RUST_OFFLINE)" $(PYTHON) -B tools/rust/build.py --base "$(RUST_DIR)" \
	--sdk "$(SDK_DIR)" --prefix "$(GNU_PREFIX)" --packages "$(RUST_PACKAGES)" \
	$(if $(RUST_JOBS),--jobs $(RUST_JOBS))
RUST_GUEST = $(PYTHON) -B tools/rust/guest.py --sdk "$(SDK_DIR)" --vendor "$(IOMMU_TEST_VENDOR)" \
	$(if $(filter %-uefi,$@),--uefi) $(if $(RUST_GUEST_JOBS),--jobs $(RUST_GUEST_JOBS)) "$(RUST_DIR)"

.PHONY: rust-deps rust-cross rust-probes rust-packages rust-vm rust-production-vm test-rust-tools test-rust test-rust-uefi \
	test-rust-native test-rust-native-uefi test-rust-selfhost test-rust-selfhost-uefi \
	test-rust-install test-rust-install-uefi benchmark-rust
# Resolve the normal production port closure explicitly. No Cargo invocation
# should start a native GCC bootstrap or overwrite a user's staged ports.
rust-deps:
	+$(MAKE) sdk BUILD_DIR="$(RUST_INPUTS)" LTO_DEFAULT=1 SELF_TESTS=0 SCHED_DEBUG=0
	+GNU_PRODUCTS="$(GNU_CROSS_DIR)/products" $(PYTHON) tools/tpkg.py lock create \
	  --runtime-only $(TPKG_SELECTION_FLAGS) --build-dir "$(RUST_INPUTS)" --sdk "$(RUST_INPUTS)/sdk" \
	  "$(RUST_INPUTS)/packages.lock" gcc make tar sed libssl-dev libcurl4-openssl-dev zlib1g-dev

rust-cross rust-probes rust-packages: sdk
	$(RUST_BUILD) $(patsubst rust-%,%,$@)

test-rust-tools: rust-packages
	$(PYTHON) -B tests/rust/toolchain.py "$(RUST_DIR)" "$(SDK_DIR)" "$(RUST_PACKAGES)" \
	  $(if $(RUST_JOBS),--jobs $(RUST_JOBS))

rust-vm:
	+$(MAKE) disk disk-uefi root-programs check-gpr BUILD_DIR="$(RUST_DIR)/vm" $(RUST_VM_FLAGS)

test-rust test-rust-uefi: rust-probes rust-vm
	$(RUST_GUEST) "$(RUST_DIR)/probes" tests/rust/runtime.sh

test-rust-native test-rust-native-uefi: sdk rust-vm
	$(RUST_BUILD) native
	$(RUST_GUEST) "$(RUST_DIR)/native" tests/rust/native.sh --workload-mib 768

# Exercise the native transaction and the in-guest dependency solver on a
# production SDK closure. Use saved GCC products just as the demo does.
RUST_MANAGER = $(RUST_DIR)/manager
rust-production-vm:
	+$(MAKE) disk disk-uefi root-programs check-gpr sdk BUILD_DIR="$(RUST_DIR)/vm-perf" \
	  $(RUST_VM_FLAGS) USER_LTO=1 KERNEL_LTO=1

test-rust-install test-rust-install-uefi: rust-packages rust-production-vm
	@mkdir -p "$(RUST_MANAGER)"
	+GNU_PRODUCTS="$(GNU_CROSS_DIR)/products" $(PYTHON) tools/tpkg.py lock create \
	  --runtime-only $(TPKG_SELECTION_FLAGS) --build-dir "$(RUST_MANAGER)" --sdk "$(RUST_DIR)/vm-perf/sdk" \
	  "$(RUST_MANAGER)/packages.lock" gcc tpkg libcurl4t64 libssl3t64 libm-dev zlib1g
	$(PYTHON) tools/tpkg.py lock stage --build-dir "$(RUST_MANAGER)" --sdk "$(RUST_DIR)/vm-perf/sdk" \
	  "$(RUST_MANAGER)/packages.lock"
	$(RUST_GUEST) "$(RUST_MANAGER)/ports-root" tests/rust/native.sh --install --workload-mib 2048

# Exercise a standalone Rust port through the normal production resolver.
# Only the preinstalled shared libraries are available to the new binary.
RUST_APP_TEST := $(RUST_DIR)/app-test
.PHONY: test-elfx86exts test-elfx86exts-uefi
test-elfx86exts test-elfx86exts-uefi: rust-production-vm
	+GNU_PRODUCTS="$(GNU_CROSS_DIR)/products" $(PYTHON) tools/tpkg.py lock create \
	  --runtime-only $(TPKG_SELECTION_FLAGS) --build-dir "$(RUST_APP_TEST)" --sdk "$(RUST_DIR)/vm-perf/sdk" \
	  "$(RUST_APP_TEST)/elfx86exts.lock" elfx86exts
	+GNU_PRODUCTS="$(GNU_CROSS_DIR)/products" $(PYTHON) tools/ports.py stage $(TPKG_SELECTION_FLAGS) \
	  --build-dir "$(RUST_APP_TEST)" --sdk "$(RUST_DIR)/vm-perf/sdk" \
	  --port tpkg --port libgcc-s1 --port binutils --port mandoc --port coreutils --port grep
	$(RUST_GUEST) "$(RUST_APP_TEST)/ports-root" tests/rust/elfx86exts.sh \
	  --install-lock "$(RUST_APP_TEST)/elfx86exts.lock" --workload-mib 64

test-rust-selfhost test-rust-selfhost-uefi: sdk rust-vm
	$(RUST_BUILD) selfhost
	$(RUST_GUEST) "$(RUST_DIR)/native" tests/rust/selfhost.sh --workload-mib 6144

benchmark-rust: sdk rust-production-vm
	$(RUST_BUILD) bench
	$(RUST_GUEST) "$(RUST_DIR)/probes" tests/rust/benchmark.sh --benchmark \
	  $(if $(RUST_VCPU_PINS),--vcpu-pins "$(RUST_VCPU_PINS)") $(if $(RUST_HELPERS),--helper-cpus "$(RUST_HELPERS)")

# Use saved compiler products. Only the tiny example crate is built in the VM.
CARGO_HTTP2_DIR ?= $(abspath $(BUILD_DIR)/cargo-http2)
.PHONY: test-cargo-http2 test-cargo-http2-uefi
test-cargo-http2 test-cargo-http2-uefi:
	+$(MAKE) $(if $(filter %-uefi,$@),disk-uefi,disk) root-programs check-gpr sdk \
	  BUILD_DIR="$(CARGO_HTTP2_DIR)/vm" $(RUST_VM_FLAGS) USER_LTO=1 KERNEL_LTO=1
	+GNU_PRODUCTS="$(or $(GNU_PRODUCTS),$(GNU_CROSS_DIR)/products)" $(PYTHON) -B tools/ports.py stage \
	  $(TPKG_SELECTION_FLAGS) --port gcc --port rustc --port libstd-rust-dev --port cargo --port libcurl4t64 \
	  --build-dir "$(CARGO_HTTP2_DIR)" --sdk "$(CARGO_HTTP2_DIR)/vm/sdk"
	$(PYTHON) -B tools/rust/http2.py "$(CARGO_HTTP2_DIR)/vm" "$(CARGO_HTTP2_DIR)/ports-root" \
	  --vendor "$(IOMMU_TEST_VENDOR)" $(if $(RUST_GUEST_JOBS),--jobs $(RUST_GUEST_JOBS)) \
	  $(if $(filter %-uefi,$@),--uefi)
