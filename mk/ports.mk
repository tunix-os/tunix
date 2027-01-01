# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

# Opt-in native SDK and package workflow. Existing boot targets remain independent.
SDK_DIR ?= $(abspath $(BUILD_DIR)/sdk)
PORT ?=
TPKG_BINARY_ONLY ?= 0
TPKG_EXACT ?= 0
TPKG_SELECTION_FLAGS = $(if $(filter 1,$(TPKG_EXACT)),--exact) $(if $(filter 1,$(TPKG_BINARY_ONLY)),--binary-only)
# Feature overrides belong to the selected userland, never to the recovery
# checkers or the SDK's own bootstrap dependencies.
PORTS_FEATURE_FLAGS = $(foreach feature,$(PORTS_FEATURES),--feature "$(feature)")
TPKG_REPLAY_SDK ?= $(SDK_DIR)
TPKG_LOCK ?=
export TPKG_CACHE_DIR
# Keep maintenance builds out of the development SDK. A command-line
# BUILD_DIR selects its own workspace just as it does for ports-stage.
TPKG_TRAIN_DIR ?= $(abspath $(if $(filter command line,$(origin BUILD_DIR)),$(BUILD_DIR),$(BUILD_DIR)/optimization))
TPKG_TRAIN_SDK ?= $(if $(filter command line,$(origin SDK_DIR)),$(SDK_DIR),$(TPKG_TRAIN_DIR)/sdk)
# Cache readers never initiate a training run or need the training toolchain.
export TPKG_PGO ?= auto
export TPKG_PROFILE_DIR ?= $(TPKG_TRAIN_DIR)/feedback
export TPKG_TRAIN_VM ?= $(TPKG_TRAIN_DIR)/training-vm
# Demo's ordinary disk userland prefers GNU tools; boot/recovery stays BusyBox.
# An explicit PORTS= (including empty) retains the caller's selection.
include mk/demo-ports.mk
PORTS ?= $(if $(filter demo live-usb,$(MAKECMDGOALS)),$(DEMO_PORTS))
.PHONY: sdk ports-list ports-plan port-fetch port-build port-test ports-stage test-ports
sdk: native-libc device-library audio-library $(BUILD_DIR)/userspace/ld.so $(BUILD_DIR)/userspace/libc.so.1
	$(PYTHON) tools/sdk.py --build-dir "$(BUILD_DIR)" --output "$(SDK_DIR)" --cc "$(CC)" --ar "$(USER_AR)" --ranlib "$(USER_RANLIB)"
ports-list:
	$(PYTHON) tools/ports.py list
# A plan reads the actual SDK of the chosen workspace. Do not rerun the SDK
# recipe here. In particular a dry run should never invoke a compiler.
PORTS_PLAN_DIR ?= $(if $(filter command line,$(origin BUILD_DIR)),$(BUILD_DIR),$(DEMO_BUILD_DIR))
PORTS_PLAN_SDK ?= $(if $(filter command line,$(origin SDK_DIR)),$(SDK_DIR),$(abspath $(PORTS_PLAN_DIR))/sdk)
.PHONY: ports-optimization
ports-optimization:
	@$(PYTHON) tools/ports.py optimization $(PORTS_FEATURE_FLAGS) --build-dir "$(PORTS_PLAN_DIR)" --sdk "$(PORTS_PLAN_SDK)" \
	  $(foreach port,$(or $(PORT),$(PORTS)),--port "$(port)")
ports-plan:
ifneq ($(strip $(TPKG_LOCK)),)
	$(if $(strip $(PORTS_FEATURES)),$(error A tpkg lock already fixes the port features))
	@$(PYTHON) tools/tpkg.py lock plan --build-dir "$(PORTS_PLAN_DIR)" \
	  --sdk "$(if $(filter command line,$(origin TPKG_REPLAY_SDK)),$(TPKG_REPLAY_SDK),$(PORTS_PLAN_SDK))" "$(TPKG_LOCK)"
else
	@$(PYTHON) tools/ports.py plan $(TPKG_SELECTION_FLAGS) $(PORTS_FEATURE_FLAGS) \
	  --build-dir "$(PORTS_PLAN_DIR)" --sdk "$(PORTS_PLAN_SDK)" \
	  $(foreach port,$(or $(PORT),$(PORTS),$(DEMO_PORTS)),--port "$(port)")
endif
ifeq ($(strip $(PORT) $(PORTS)),)
	@echo 'Signed resolver dependencies'
ifneq ($(strip $(DNS_LIBS_LOCK)),)
	@$(PYTHON) tools/tpkg.py lock plan --build-dir "$(PORTS_PLAN_DIR)/dns-libs" --sdk "$(PORTS_PLAN_SDK)" "$(DNS_LIBS_LOCK)"
else
	@$(PYTHON) tools/ports.py plan $(TPKG_SELECTION_FLAGS) \
	  --build-dir "$(PORTS_PLAN_DIR)/dns-libs" --sdk "$(PORTS_PLAN_SDK)" $(foreach p,$(DNS_PORTS),--port $(p))
endif
	@echo 'Embedded recovery checkers'
ifneq ($(strip $(BOOT_CHECKERS_LOCK)),)
	@$(PYTHON) tools/tpkg.py lock plan --build-dir "$(PORTS_PLAN_DIR)/boot-checkers" --sdk "$(PORTS_PLAN_SDK)" "$(BOOT_CHECKERS_LOCK)"
else
	@$(PYTHON) tools/ports.py plan $(TPKG_SELECTION_FLAGS) \
	  --build-dir "$(PORTS_PLAN_DIR)/boot-checkers" --sdk "$(PORTS_PLAN_SDK)" \
	  --feature e2fsprogs.recovery=on --feature dosfstools.recovery=on --port e2fsprogs --port dosfstools
endif
endif
port-fetch:
	$(PYTHON) tools/ports.py fetch --port "$(PORT)" --build-dir "$(BUILD_DIR)"
port-build port-test: sdk
	+$(PYTHON) tools/ports.py $(if $(filter port-test,$@),test,build) $(PORTS_FEATURE_FLAGS) --port "$(PORT)" --build-dir "$(BUILD_DIR)" --sdk "$(SDK_DIR)"
ifneq ($(strip $(TPKG_LOCK)),)
ports-stage:
	$(if $(strip $(PORTS_FEATURES)),$(error A tpkg lock already fixes the port features))
	+$(PYTHON) tools/tpkg.py lock stage --build-dir "$(BUILD_DIR)" --sdk "$(TPKG_REPLAY_SDK)" "$(TPKG_LOCK)"
else
ports-stage: sdk
	+$(PYTHON) tools/ports.py stage $(TPKG_SELECTION_FLAGS) $(PORTS_FEATURE_FLAGS) \
	  $(foreach port,$(PORTS),--port "$(port)") --build-dir "$(BUILD_DIR)" --sdk "$(SDK_DIR)"
endif
# Train against the release SDK even when invoked from a development build.
.PHONY: port-train port-sample port-promote port-unpin port-training-vm
port-training-vm:
	+$(MAKE) disk root-programs check-gpr sdk BUILD_DIR="$(TPKG_TRAIN_VM)" \
	  ROOT_DISK=1 ROOT_TRANSPORT=ahci ROOT_BOOT_TEST=1 BUSYBOX=1 BASH=0 \
	  SELF_TESTS=0 SCHED_DEBUG=0 USER_LTO=1 KERNEL_LTO=1
port-train: port-training-vm
port-train port-sample port-promote port-unpin:
	+$(MAKE) sdk BUILD_DIR="$(TPKG_TRAIN_DIR)" SDK_DIR="$(TPKG_TRAIN_SDK)" \
	  LTO_DEFAULT=1 USER_LTO=1 SELF_TESTS=0 SCHED_DEBUG=0
	+IOMMU_TEST_VENDOR="$(IOMMU_TEST_VENDOR)" GNU_PRODUCTS="$(or $(GNU_PRODUCTS),$(GNU_CROSS_DIR)/products)" \
	  $(PYTHON) -B tools/ports.py \
	  $(patsubst port-%,%,$@) $(if $(filter port-sample,$@),$(TPKG_SELECTION_FLAGS)) \
	  $(PORTS_FEATURE_FLAGS) --port "$(PORT)" \
	  --build-dir "$(TPKG_TRAIN_DIR)" --sdk "$(TPKG_TRAIN_SDK)"
test-ports:
	$(PYTHON) tests/ports_test.py $(DEMO_PORTS)
	$(PYTHON) tests/tpkg/dependency_tracker.py
	$(PYTHON) -B tests/tpkg/optimization.py "$(BUILD_DIR)"
test: test-ports
.PHONY: benchmark-pgo-sqlite benchmark-pgo-libc benchmark-pgo-network test-optimization-toolchain
# Exercise the shipped compilers as a regular user, without a compiler bootstrap.
OPT_TOOLCHAIN_DIR = $(TPKG_TRAIN_DIR)/optimization-toolchain
test-optimization-toolchain: port-training-vm
	+GNU_PRODUCTS="$(or $(GNU_PRODUCTS),$(GNU_CROSS_DIR)/products)" $(PYTHON) -B tools/ports.py stage \
	  --binary-only --port gcc --port rustc --port libstd-rust-dev \
	  --build-dir "$(OPT_TOOLCHAIN_DIR)" --sdk "$(TPKG_TRAIN_VM)/sdk"
	$(PYTHON) -B tools/pgo_guest.py "$(TPKG_TRAIN_VM)" "$(OPT_TOOLCHAIN_DIR)/ports-root" \
	  tests/optimization/toolchain.sh "$(OPT_TOOLCHAIN_DIR)/guest" \
	  --cpus "$(or $(RUST_GUEST_JOBS),4)" --vendor "$(IOMMU_TEST_VENDOR)"

# Compare archived binaries without replacing the private trial's staging
# tree. Once promoted, the test can run without any of the training files.
benchmark-pgo-sqlite: port-training-vm
	+TPKG_PGO=$(if $(wildcard $(TPKG_PROFILE_DIR)/sqlite3/profile.json),sqlite3,auto) \
	  $(PYTHON) tools/ports.py stage --binary-only --port sqlite3 --port libsqlite3-dev \
	  --build-dir "$(TPKG_TRAIN_DIR)/sqlite-trial" --sdk "$(TPKG_TRAIN_VM)/sdk"
	+TPKG_PGO=0 $(PYTHON) tools/ports.py stage --binary-only --port sqlite3 --port libsqlite3-dev \
	  --build-dir "$(TPKG_TRAIN_DIR)/sqlite-control" --sdk "$(TPKG_TRAIN_VM)/sdk"
	+$(PYTHON) -B tests/optimization/holdout.py sqlite --vm "$(TPKG_TRAIN_VM)" \
	  --baseline "$(TPKG_TRAIN_DIR)/sqlite-control" --candidate "$(TPKG_TRAIN_DIR)/sqlite-trial" \
	  --output "$(TPKG_TRAIN_DIR)/sqlite-times" --vendor "$(IOMMU_TEST_VENDOR)"

benchmark-pgo-libc: port-training-vm
	+$(PYTHON) -B tests/optimization/holdout.py libc --vm "$(TPKG_TRAIN_VM)" \
	  --cc "$(or $(TUNIX_CROSS_CC),$(GNU_PREFIX)/bin/x86_64-unknown-tunix-gcc)" \
	  --output "$(TPKG_TRAIN_DIR)/libc-times" --vendor "$(IOMMU_TEST_VENDOR)"

benchmark-pgo-network: check-qemu
	+$(PYTHON) -B tests/optimization/network.py "$(BUILD_DIR)/pgo-network" \
	  --make "$(MAKE)" --cc "$(or $(TUNIX_CROSS_CC),$(GNU_PREFIX)/bin/x86_64-unknown-tunix-gcc)" \
	  --vendor "$(IOMMU_TEST_VENDOR)" --cpus "$(SERVICE_BENCH_VCPU_CPUS)" \
	  --helpers "$(SERVICE_BENCH_HELPER_CPUS)"
ifneq ($(strip $(PORTS) $(TPKG_LOCK)),)
root-image root-reset: ports-stage
endif
.PHONY: test-sdk test-sdk-uefi test-sdk-tools
SDK_GUEST = $(PYTHON) tools/sdk_guest_test.py --build-dir "$(BUILD_DIR)" --root-fs "$(ROOT_FS)"
COMPRESSION_TEST_CPUS ?= 2
test-sdk-tools: sdk
	$(PYTHON) tests/sdk_test.py --sdk "$(SDK_DIR)"
test-sdk test-sdk-uefi test-compression-pressure: sdk
	+$(PYTHON) tools/ports.py stage --exact --port sdk-smoke --build-dir "$(BUILD_DIR)" --sdk "$(SDK_DIR)"
	+$(SDK_GUEST) $(if $(filter %-uefi,$@),--uefi) $(if $(filter test-compression-pressure,$@),--pressure --pressure-cpus "$(COMPRESSION_TEST_CPUS)")

# PIC and executable objects have independent flag stamps and build directories.
# The recursive native-libc target reuses the normal C/import/IFUNC rules.
.PHONY: shared-libc force-shared-libc
shared-libc: $(BUILD_DIR)/userspace/libc.so.1
$(BUILD_DIR)/userspace/libc.so.1: force-shared-libc
	@mkdir -p "$(@D)"
	+$(MAKE) native-libc BUILD_DIR="$(BUILD_DIR)/shared-libc" USER_LIBC_PIC=1
	+$(CC) -nostdlib -shared -fPIC $(if $(filter 1,$(USER_LTO_ENABLED)),-flto=jobserver) \
	  -Wl,-z,shstk,-z,now,-z,relro,-z,max-page-size=4096,--hash-style=sysv,-soname,libc.so.1 \
	  -Wl,--whole-archive "$(BUILD_DIR)/shared-libc/userspace/libc.a" -Wl,--no-whole-archive \
	  -lgcc -o "$@"

.PHONY: test-image-layout
test: test-image-layout
test-image-layout: $(BUILD_DIR)/tests/image_layout_test
	$<
$(BUILD_DIR)/tests/image_layout_test: tests/image_layout_test.cpp include/tunix/image_layout.hpp include/tunix/loader_object.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -fsanitize=address,undefined \
	  -fno-sanitize-recover=all -Iinclude "$<" -o "$@"

.PHONY: test-compression-pressure

.PHONY: test-bash-tools-uefi
test-bash-tools-uefi: sdk
	+$(PYTHON) tools/ports.py stage --exact --port bash --port sdk-smoke --build-dir "$(BUILD_DIR)" --sdk "$(SDK_DIR)"
	+$(SDK_GUEST) --bash-tools --uefi

# Pass a native GNU Make executable to qualify recursive FIFO token sharing.
.PHONY: benchmark-pipes pipe-benchmark-run
benchmark-pipes:
	+$(MAKE) pipe-benchmark-run LTO_DEFAULT=1 SELF_TESTS=0 SCHED_DEBUG=0
pipe-benchmark-run: sdk
	+$(PYTHON) tools/ports.py stage --exact --port bash --port sdk-smoke --build-dir "$(BUILD_DIR)" --sdk "$(SDK_DIR)"
	+$(SDK_GUEST) --uefi --bash-tools --pipe-benchmark \
	  --vcpu-pins "$(USERLAND_BENCH_VCPUS)" --helper-cpus "$(USERLAND_BENCH_HELPERS)" \
	  $(if $(JOBSERVER_TEST_MAKE),--jobserver-make "$(JOBSERVER_TEST_MAKE)")

.PHONY: test-terminal-tools test-terminal-tools-uefi
test-terminal-tools test-terminal-tools-uefi: sdk
	+$(PYTHON) tools/ports.py stage --exact --port wave4-smoke --build-dir "$(BUILD_DIR)" --sdk "$(SDK_DIR)"
	+$(SDK_GUEST) --terminal-tools $(if $(filter %-uefi,$@),--uefi)

# Both paths execute the actual packaged profile in Tunix, never on Linux.
.PHONY: test-coreutils test-coreutils-uefi
test-coreutils: sdk
	+$(PYTHON) tools/ports.py test --port coreutils --build-dir "$(BUILD_DIR)" --sdk "$(SDK_DIR)"
test-coreutils-uefi: sdk
	+$(PYTHON) tools/ports.py stage --exact --port coreutils --port coreutils-smoke --build-dir "$(BUILD_DIR)" --sdk "$(SDK_DIR)"
	+$(SDK_GUEST) --coreutils --uefi

.PHONY: test-userland-tools test-userland-tools-uefi
test-userland-tools test-userland-tools-uefi: sdk
	+$(PYTHON) tools/ports.py stage --exact --port wave3-smoke --build-dir "$(BUILD_DIR)" --sdk "$(SDK_DIR)"
	+$(SDK_GUEST) --utilities $(if $(filter %-uefi,$@),--uefi)

# Select pins for the current host; the defaults below describe the 9950X only.
USERLAND_BENCH_VCPUS ?= 1,2
USERLAND_BENCH_HELPERS ?= 0,8,16,24
.PHONY: benchmark-userland userland-benchmark-run
benchmark-userland:
	+$(MAKE) userland-benchmark-run LTO_DEFAULT=1 SELF_TESTS=0 SCHED_DEBUG=0 PERF_TESTS=0
userland-benchmark-run: sdk
	+$(PYTHON) tools/ports.py stage --exact --port wave3-smoke --build-dir "$(BUILD_DIR)" --sdk "$(SDK_DIR)"
	+$(SDK_GUEST) --utilities-benchmark \
	  --vcpu-pins "$(USERLAND_BENCH_VCPUS)" --helper-cpus "$(USERLAND_BENCH_HELPERS)"

.PHONY: test-vim test-vim-uefi
test-vim test-vim-uefi: sdk
	+$(PYTHON) tools/ports.py stage --exact --port vim-smoke --build-dir "$(BUILD_DIR)" --sdk "$(SDK_DIR)"
	+$(SDK_GUEST) --vim $(if $(filter %-uefi,$@),--uefi)

.PHONY: test-https test-https-uefi
test-https test-https-uefi: sdk
	+$(PYTHON) tools/ports.py stage --exact --port wave6-smoke --build-dir "$(BUILD_DIR)" --sdk "$(SDK_DIR)"
	+$(SDK_GUEST) --https-tools $(if $(filter %-uefi,$@),--uefi) $(if $(filter 1,$(HTTPS_INTERNET)),--https-internet) $(if $(filter 1,$(HTTPS_BENCHMARK)),--https-benchmark)

.PHONY: benchmark-https
benchmark-https:
	+$(MAKE) test-https HTTPS_BENCHMARK=1 LTO_DEFAULT=1 SELF_TESTS=0 SCHED_DEBUG=0 PERF_TESTS=0

.PHONY: test-wave7-tools test-wave7-tools-uefi
test-wave7-tools test-wave7-tools-uefi: sdk
	+$(PYTHON) tools/ports.py stage --exact --port wave7-smoke --build-dir "$(BUILD_DIR)" --sdk "$(SDK_DIR)"
	+$(SDK_GUEST) --wave7-tools $(if $(filter %-uefi,$@),--uefi)

STORAGE_TEST_TRANSPORT ?= ahci
STORAGE_TEST_VENDOR ?= $(IOMMU_TEST_VENDOR)
.PHONY: test-storage-tools test-storage-tools-uefi
test-storage-tools test-storage-tools-uefi: sdk
	+$(PYTHON) tools/ports.py stage --exact --port storage-smoke --build-dir "$(BUILD_DIR)" --sdk "$(SDK_DIR)"
	+$(SDK_GUEST) --storage-tools --transport "$(STORAGE_TEST_TRANSPORT)" --vendor "$(STORAGE_TEST_VENDOR)" $(if $(filter %-uefi,$@),--uefi)

.PHONY: test-tpkg-tools test-tpkg-tools-uefi
test-tpkg-tools test-tpkg-tools-uefi: sdk
	+$(PYTHON) tools/ports.py stage --exact --port tpkg-smoke --build-dir "$(BUILD_DIR)" --sdk "$(SDK_DIR)"
	+$(SDK_GUEST) --tpkg-tools $(if $(filter %-uefi,$@),--uefi)

# Exercise crash boundaries in the production replay function, using a disposable
# user namespace for the installer's root-owned destination checks.
.PHONY: test-tpkg-fences
test-tpkg-fences:
	unshare -Ur $(PYTHON) tests/tpkg/fences.py

include mk/gnu-cross.mk

# Replay the package lock in a separate image tree so qualification never
# changes the package selection used by make demo.
GNU_DEV_DIR := $(abspath $(BUILD_DIR)/gnu-development)
GNU_DEV_PORTS := gcc make gawk m4 patch pkgconf bison libbison-dev flex libfl-dev bash coreutils grep sed ed findutils diffutils tar xz
.PHONY: gnu-development-root test-gnu-seed test-gnu-target
gnu-development-root: sdk
	@mkdir -p "$(GNU_DEV_DIR)"
	+GNU_PRODUCTS="$(GNU_CROSS_DIR)/products" $(PYTHON) tools/tpkg.py lock create --build-dir "$(BUILD_DIR)" \
	  --sdk "$(SDK_DIR)" "$(GNU_DEV_DIR)/packages.lock" $(GNU_DEV_PORTS)
	$(PYTHON) tools/tpkg.py lock stage --build-dir "$(GNU_DEV_DIR)" --sdk "$(SDK_DIR)" "$(GNU_DEV_DIR)/packages.lock"

test-gnu-seed: gnu-development-root
	+$(SDK_GUEST) --toolchain-root "$(GNU_DEV_DIR)/ports-root"

test-gnu-target: sdk
	+$(PYTHON) tools/toolchain_probe.py --build-dir "$(BUILD_DIR)" --prefix "$(GNU_PREFIX)" --output "$(GNU_DEV_DIR)/probes"
	+$(SDK_GUEST) --toolchain-probes "$(GNU_DEV_DIR)/probes"

.PHONY: gnu-perl
gnu-perl: gnu-development-root
	+$(PYTHON) tools/toolchain_native_port.py perl "$(BUILD_DIR)" "$(GNU_DEV_DIR)/ports-root" "$(GNU_DEV_DIR)/packages.lock"
	+GNU_PRODUCTS="$(GNU_CROSS_DIR)/products" $(PYTHON) tools/ports.py build --port perl --build-dir "$(BUILD_DIR)" --sdk "$(SDK_DIR)"

.PHONY: gnu-bootstrap-sources gnu-maintainer-root
gnu-bootstrap-sources:
	$(PYTHON) tools/toolchain_bundle.py "$(BUILD_DIR)" "$(GNU_DEV_DIR)/sources.tar"

gnu-maintainer-root: gnu-libtool
	+GNU_PRODUCTS="$(GNU_CROSS_DIR)/products" $(PYTHON) tools/tpkg.py lock create --build-dir "$(BUILD_DIR)" \
	  --sdk "$(SDK_DIR)" "$(GNU_DEV_DIR)/maintainer.lock" $(GNU_DEV_PORTS) autoconf automake libtool libltdl-dev texinfo
	$(PYTHON) tools/tpkg.py lock stage --build-dir "$(GNU_DEV_DIR)/maintainer" --sdk "$(SDK_DIR)" "$(GNU_DEV_DIR)/maintainer.lock"

.PHONY: test-gnu-maintainers
test-gnu-maintainers: gnu-maintainer-root
	+$(SDK_GUEST) --maintainer-tools --toolchain-root "$(GNU_DEV_DIR)/maintainer/ports-root"

GNU_BOOTSTRAP_DIR ?= $(GNU_DEV_DIR)/bootstrap
GNU_BOOTSTRAP_DISK_MIB ?= 32768
.PHONY: test-gnu-bootstrap
# Keep the multi-hour guest build and its preparation out of aggregate targets.
ifneq ($(filter test-gnu-bootstrap,$(MAKECMDGOALS)),)
test-gnu-bootstrap: gnu-maintainer-root gnu-bootstrap-sources
	+$(PYTHON) tools/tpkg.py lock create --build-dir "$(BUILD_DIR)" --sdk "$(SDK_DIR)" "$(GNU_DEV_DIR)/manager.lock" tpkg
	$(PYTHON) tools/tpkg.py lock stage --build-dir "$(GNU_DEV_DIR)/manager" --sdk "$(SDK_DIR)" "$(GNU_DEV_DIR)/manager.lock"
	+$(PYTHON) tools/toolchain_bootstrap.py --build-dir "$(BUILD_DIR)" --root "$(GNU_DEV_DIR)/maintainer/ports-root" \
	  --manager-root "$(GNU_DEV_DIR)/manager/ports-root" --directory "$(GNU_BOOTSTRAP_DIR)" --sources "$(GNU_DEV_DIR)/sources.tar" \
	  $(if $(GNU_BOOTSTRAP_JOBS),--jobs "$(GNU_BOOTSTRAP_JOBS)") $(if $(GNU_BOOTSTRAP_MEMORY_MIB),--memory-mib "$(GNU_BOOTSTRAP_MEMORY_MIB)") --size-mib "$(GNU_BOOTSTRAP_DISK_MIB)"
else
test-gnu-bootstrap:
	$(error the native GCC bootstrap requires an explicit make test-gnu-bootstrap)
endif

.PHONY: test-gnu-package-install
test-gnu-package-install: gnu-development-root
	+$(PYTHON) tools/tpkg.py lock create --build-dir "$(BUILD_DIR)" --sdk "$(SDK_DIR)" "$(GNU_DEV_DIR)/manager.lock" tpkg
	$(PYTHON) tools/tpkg.py lock stage --build-dir "$(GNU_DEV_DIR)/manager" --sdk "$(SDK_DIR)" "$(GNU_DEV_DIR)/manager.lock"
	$(PYTHON) tools/toolchain_repository.py "$(BUILD_DIR)" "$(GNU_DEV_DIR)/packages.lock" "$(GNU_DEV_DIR)/install-test"
	+$(SDK_GUEST) --compiler-install --toolchain-root "$(GNU_DEV_DIR)/install-test/ports-root"


.PHONY: gnu-libtool
gnu-libtool: gnu-perl
	+GNU_PRODUCTS="$(GNU_CROSS_DIR)/products" $(PYTHON) tools/tpkg.py lock create --build-dir "$(BUILD_DIR)" \
	  --sdk "$(SDK_DIR)" "$(GNU_DEV_DIR)/libtool-build.lock" $(GNU_DEV_PORTS) perl autoconf automake texinfo
	$(PYTHON) tools/tpkg.py lock stage --build-dir "$(GNU_DEV_DIR)/libtool-build" --sdk "$(SDK_DIR)" "$(GNU_DEV_DIR)/libtool-build.lock"
	+$(PYTHON) tools/toolchain_native_port.py libtool "$(BUILD_DIR)" "$(GNU_DEV_DIR)/libtool-build/ports-root" "$(GNU_DEV_DIR)/libtool-build.lock"
	+GNU_PRODUCTS="$(GNU_CROSS_DIR)/products" $(PYTHON) tools/ports.py build --port libtool --build-dir "$(BUILD_DIR)" --sdk "$(SDK_DIR)"

# Exercise the native compiler and CMake together as an ordinary guest user.
# The test has its own package lock and never replaces the demo selection.
.PHONY: test-cache-scale
CACHE_SCALE_MIB ?= 1024
test-cache-scale: sdk
	+$(SDK_GUEST) --cache-scale "$(CACHE_SCALE_MIB)"

.PHONY: test-cmake benchmark-compile
test-cmake benchmark-compile: sdk
	@mkdir -p "$(GNU_DEV_DIR)/cmake"
	+GNU_PRODUCTS="$(GNU_CROSS_DIR)/products" $(PYTHON) tools/tpkg.py lock create --build-dir "$(BUILD_DIR)" \
	  --sdk "$(SDK_DIR)" "$(GNU_DEV_DIR)/cmake/packages.lock" $(GNU_DEV_PORTS) cmake libarchive-dev libcurl4-openssl-dev zlib1g-dev zstd gzip
	$(PYTHON) tools/tpkg.py lock stage --build-dir "$(GNU_DEV_DIR)/cmake" --sdk "$(SDK_DIR)" "$(GNU_DEV_DIR)/cmake/packages.lock"
	+$(SDK_GUEST) --toolchain-root "$(GNU_DEV_DIR)/cmake/ports-root" --cmake-source $(if $(filter benchmark-compile,$@),--compile-matrix)

SSH_BENCH_NIC ?= e1000e
SSH_BENCH_VCPUS ?= 1,2
SSH_BENCH_HELPERS ?= 0,8,16,24
.PHONY: test-openssh test-openssh-uefi benchmark-openssh
test-openssh test-openssh-uefi benchmark-openssh:
	+$(PYTHON) tools/openssh_fixture.py --build-dir "$(BUILD_DIR)" --vendor "$(IOMMU_TEST_VENDOR)" $(if $(filter %-uefi,$@),--uefi) \
	  $(if $(filter benchmark-openssh,$@),--benchmark --nic "$(SSH_BENCH_NIC)" --vcpu-pins "$(SSH_BENCH_VCPUS)" --helper-cpus "$(SSH_BENCH_HELPERS)")

APP_BENCH_DIR ?= $(BUILD_DIR)/app-bench
APP_BENCH_SAMPLES ?= 3
APP_BENCH_WORKERS ?= 1,2
APP_BENCH_SMT_VCPUS ?=
APP_BENCH_PORTS ?= openssl c-ray coremark 7zip stockfish
# C-Ray's untimed reference check hashes both renders with openssl.
# Stage that helper even when it isn't one of the timed workloads.
APP_BENCH_STAGE = $(sort $(APP_BENCH_PORTS) $(if $(filter c-ray,$(APP_BENCH_PORTS)),openssl))
.PHONY: benchmark-apps
benchmark-apps:
	+GNU_PRODUCTS="$(or $(GNU_PRODUCTS),$(GNU_CROSS_DIR)/products)" $(MAKE) ports-stage BUILD_DIR="$(APP_BENCH_DIR)" LTO_DEFAULT=1 SELF_TESTS=0 SCHED_DEBUG=0 PORTS="$(APP_BENCH_STAGE)"
	+$(PYTHON) tools/app_benchmark.py --build-dir "$(APP_BENCH_DIR)" --samples "$(APP_BENCH_SAMPLES)" $(if $(APP_BENCH_THP),--thp "$(APP_BENCH_THP)") --workers "$(APP_BENCH_WORKERS)" $(foreach port,$(APP_BENCH_PORTS),--package $(port)) \
	  --vendor "$(IOMMU_TEST_VENDOR)" $(if $(APP_BENCH_SMT_VCPUS),--smt-vcpus "$(APP_BENCH_SMT_VCPUS)",--vcpu-pins "$(USERLAND_BENCH_VCPUS)" --helper-cpus "$(USERLAND_BENCH_HELPERS)")

sdk: driver-contract
.PHONY: driver-sdk-package
driver-sdk-package:
	$(PYTHON) tools/driver_sdk.py --api "$(TUNIX_BASE_VERSION)" --output "$(DRIVER_CONTRACT_DIR)" --packages "$(BUILD_DIR)/driver-packages"

# Release keys are independent of the per-build embedded service signing key.
# Keep private keys outside the image and pass their location explicitly.
DRIVER_SIGN_DIR := $(BUILD_DIR)/driver-signing
.PHONY: driver-sign
DRIVER_SIGN_KEY ?= $(if $(DRIVER_RELEASE_PUBLIC_KEY),,$(DRIVER_TRUST_DIR)/development.pem)
driver-sign: $(DRIVER_TRUST_DIR)/release.der $(addprefix $(BUILD_DIR)/userspace/,edu-drv.elf usb-audio-drv.elf hda-drv.elf virtio-snd-drv.elf virtio-net-drv.elf e1000e-drv.elf rtl8169-drv.elf virtio-gpu-drv.elf intel-gpu-drv.elf)
	@test -n "$(DRIVER_SIGN_KEY)" || { echo "set DRIVER_SIGN_KEY to an Ed25519 private key" >&2; exit 1; }
	@mkdir -p "$(DRIVER_SIGN_DIR)"
	@set -e; export TUNIX_DRIVER_SDK="$(DRIVER_CONTRACT_DIR)"; \
	trusted=$$(mktemp); trap 'rm -f "$$trusted"' EXIT; \
	openssl pkey -in "$(DRIVER_SIGN_KEY)" -pubout -outform DER -out "$$trusted"; \
	cmp "$$trusted" "$(DRIVER_TRUST_DIR)/release.der"; \
	for spec in 'usb-audio-drv usb-audio usb:01:02' 'hda-drv audio 8086:2668,8086:293e' 'virtio-snd-drv audio 1af4:1059' 'edu-drv edu 1234:11e8' 'e1000e-drv nic 8086:10d3' 'virtio-net-drv nic 1af4:1041' \
	            'rtl8169-drv nic 10ec:8168' 'virtio-gpu-drv gpu 1af4:1050' \
	            'intel-gpu-drv gpu 8086:46d0,8086:46d1,8086:46d2,8086:46d3,8086:46d4'; do \
	  set -- $$spec; data/driver-sdk/driverctl sign "$(DRIVER_SIGN_KEY)" \
	    "$(BUILD_DIR)/userspace/$$1.elf" "$$1" "$$2" "$$3" "$(DRIVER_SIGN_DIR)/$$1.record"; \
	done

# Reuse a populated native toolchain root; never bootstrap GCC for this test.
DRIVER_TEST_ROOT ?= $(DEMO_BUILD_DIR)
DRIVER_TEST_CPUS ?= 2
.PHONY: test-driver-sdk
test-driver-sdk: driver-sdk-package
	+$(MAKE) disk root-programs sdk BUILD_DIR="$(BUILD_DIR)/driver-test" ROOT_DISK=1 ROOT_TRANSPORT=ahci \
	  ROOT_BOOT_TEST=1 BUSYBOX=1 BASH=0 SELF_TESTS=0 SCHED_DEBUG=0
	$(PYTHON) tools/driver_sdk_fixture.py --cpus "$(DRIVER_TEST_CPUS)" "$(DRIVER_TEST_ROOT)" "$(BUILD_DIR)/driver-test" \
	  "$(BUILD_DIR)/driver-packages/tunix-driver-dev-$(TUNIX_BASE_VERSION).tpkg"

.PHONY: test-driver-contract
test-driver-contract: driver-sign
	$(HOST_CXX) -std=c++20 -Iinclude -Ikernel/include tests/driver-sdk/contract.cpp -o "$(DRIVER_SIGN_DIR)/contract-test"
	@set -e; for spec in 'edu-drv edu' 'usb-audio-drv usb-audio' 'hda-drv hda' 'virtio-snd-drv virtio-snd' 'virtio-net-drv virtio-net' 'e1000e-drv e1000e' 'rtl8169-drv rtl8169' 'virtio-gpu-drv virtio-gpu' 'intel-gpu-drv intel-gpu'; do \
	  set -- $$spec; "$(DRIVER_SIGN_DIR)/contract-test" "$(BUILD_DIR)/userspace/$$1.elf" "$(DRIVER_CONTRACT_DIR)/$$2.json"; \
	done
root-programs: driver-sign

.PHONY: test-disk-drivers
test-disk-drivers:
	+$(MAKE) disk root-programs BUILD_DIR="$(BUILD_DIR)/disk-driver" ROOT_DISK=1 ROOT_TRANSPORT=ahci \
	  ROOT_BOOT_TEST=1 BUSYBOX=1 BASH=0 SELF_TESTS=0 SCHED_DEBUG=0
	$(PYTHON) tools/disk_driver_fixture.py "$(abspath $(BUILD_DIR)/disk-driver)" "$(abspath $(BUILD_DIR)/disk-driver-results)"

# Deliberately separate the production guest and host-only controls.
# Linux host backing for benchmark-vm and the paired platform guests only.
export HOST_THP ?= inherit
.PHONY: benchmark-vm benchmark-vm-fragment vm-benchmark-run
benchmark-vm benchmark-vm-fragment:
	+$(MAKE) vm-benchmark-run LTO_DEFAULT=1 SELF_TESTS=0 SCHED_DEBUG=0 \
	  VM_BENCHMARK=$(if $(filter %-fragment,$@),fragment,normal)
vm-benchmark-run: sdk
	+$(SDK_GUEST) --vm-benchmark $(if $(filter fragment,$(VM_BENCHMARK)),fragment,normal) --vcpu-pins "$(USERLAND_BENCH_VCPUS)" \
	  --helper-cpus "$(USERLAND_BENCH_HELPERS)"

# Same API workload on Tunix and an optional local Linux initramfs.
# Keep the Linux reference in a separate invocation to isolate the guests.
PLATFORM_WORKERS ?= 4
PLATFORM_TRIALS ?= 3
PLATFORM_MEMORY_MIB ?= 8192
PLATFORM_RESULTS ?= $(BUILD_DIR)/platform
PLATFORM_BENCH = $(PYTHON) tools/platform_probe.py --build-dir "$(abspath $(BUILD_DIR))" \
  --workers "$(PLATFORM_WORKERS)" --trials "$(PLATFORM_TRIALS)" --memory-mib "$(PLATFORM_MEMORY_MIB)" \
  --vcpu-pins "$(USERLAND_BENCH_VCPUS)" --helper-cpus "$(USERLAND_BENCH_HELPERS)" \
  --vendor "$(IOMMU_TEST_VENDOR)"

.PHONY: test-platform-probe
test: test-platform-probe
test-platform-probe:
	PYTHONDONTWRITEBYTECODE=1 $(PYTHON) tests/platform_probe_test.py

.PHONY: benchmark-platform benchmark-platform-uefi platform-benchmark-run benchmark-platform-linux
benchmark-platform benchmark-platform-uefi:
	+$(MAKE) platform-benchmark-run LTO_DEFAULT=1 SELF_TESTS=0 SCHED_DEBUG=0 \
	  PLATFORM_EFI=$(if $(filter %-uefi,$@),1,0)
platform-benchmark-run: sdk
	+$(MAKE) $(if $(filter 1,$(PLATFORM_EFI)),disk-uefi,disk) root-programs check-gpr \
	  BUILD_DIR="$(BUILD_DIR)/ports-vm" ROOT_DISK=1 ROOT_TRANSPORT=ahci \
	  ROOT_BOOT_TEST=1 BUSYBOX=1 BASH=0 SELF_TESTS=0 SCHED_DEBUG=0
	$(PLATFORM_BENCH) --output "$(PLATFORM_RESULTS)/$(if $(filter 1,$(PLATFORM_EFI)),uefi,bios)" \
	  $(if $(filter 1,$(PLATFORM_EFI)),--uefi)
benchmark-platform-linux:
	+$(MAKE) sdk LTO_DEFAULT=1 SELF_TESTS=0 SCHED_DEBUG=0
	$(PLATFORM_BENCH) --output "$(PLATFORM_RESULTS)/linux" --linux \
	  $(if $(PLATFORM_LINUX_KERNEL),--kernel "$(PLATFORM_LINUX_KERNEL)")
