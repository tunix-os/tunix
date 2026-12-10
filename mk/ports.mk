# Opt-in native SDK and package workflow. Existing boot targets remain independent.
SDK_DIR ?= $(abspath $(BUILD_DIR)/sdk)
PORT ?=
TPKG_BINARY_ONLY ?= 0
TPKG_EXACT ?= 0
TPKG_REPLAY_SDK ?= $(SDK_DIR)
TPKG_LOCK ?=
export TPKG_CACHE_DIR
# Demo's ordinary disk userland prefers GNU tools; boot/recovery stays BusyBox.
# An explicit PORTS= (including empty) retains the caller's selection.
include mk/demo-ports.mk
PORTS ?= $(if $(filter demo live-usb,$(MAKECMDGOALS)),$(DEMO_PORTS))
.PHONY: sdk ports-list port-fetch port-build port-test ports-stage test-ports
sdk: native-libc $(BUILD_DIR)/userspace/ld.so $(BUILD_DIR)/userspace/libc.so.1
	$(PYTHON) tools/sdk.py --build-dir "$(BUILD_DIR)" --output "$(SDK_DIR)" --cc "$(CC)" --ar "$(USER_AR)" --ranlib "$(USER_RANLIB)"
ports-list:
	$(PYTHON) tools/ports.py list
port-fetch:
	$(PYTHON) tools/ports.py fetch --port "$(PORT)" --build-dir "$(BUILD_DIR)"
port-build port-test: sdk
	+$(PYTHON) tools/ports.py $(if $(filter port-test,$@),test,build) --port "$(PORT)" --build-dir "$(BUILD_DIR)" --sdk "$(SDK_DIR)"
ifneq ($(strip $(TPKG_LOCK)),)
ports-stage:
	+$(PYTHON) tools/tpkg.py lock stage --build-dir "$(BUILD_DIR)" --sdk "$(TPKG_REPLAY_SDK)" "$(TPKG_LOCK)"
else
ports-stage: sdk
	+$(PYTHON) tools/ports.py stage $(if $(filter 1,$(TPKG_BINARY_ONLY)),--binary-only) $(if $(filter 1,$(TPKG_EXACT)),--exact) $(foreach port,$(PORTS),--port "$(port)") --build-dir "$(BUILD_DIR)" --sdk "$(SDK_DIR)"
endif
test-ports:
	$(PYTHON) tests/ports_test.py
test: test-ports
ifneq ($(strip $(PORTS) $(TPKG_LOCK)),)
root-image root-reset: ports-stage
endif
.PHONY: test-sdk test-sdk-uefi test-sdk-tools
COMPRESSION_TEST_CPUS ?= 2
test-sdk-tools: sdk
	$(PYTHON) tests/sdk_test.py --sdk "$(SDK_DIR)"
test-sdk test-sdk-uefi test-compression-pressure: sdk
	+$(PYTHON) tools/ports.py stage --exact --port sdk-smoke --build-dir "$(BUILD_DIR)" --sdk "$(SDK_DIR)"
	+$(PYTHON) tools/sdk_guest_test.py --build-dir "$(BUILD_DIR)" $(if $(filter %-uefi,$@),--uefi) $(if $(filter test-compression-pressure,$@),--pressure --pressure-cpus "$(COMPRESSION_TEST_CPUS)")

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
	+$(PYTHON) tools/sdk_guest_test.py --build-dir "$(BUILD_DIR)" --bash-tools --uefi

# Pass a native GNU Make executable to qualify recursive FIFO token sharing.
.PHONY: benchmark-pipes pipe-benchmark-run
benchmark-pipes:
	+$(MAKE) pipe-benchmark-run LTO_DEFAULT=1 SELF_TESTS=0 SCHED_DEBUG=0
pipe-benchmark-run: sdk
	+$(PYTHON) tools/ports.py stage --exact --port bash --port sdk-smoke --build-dir "$(BUILD_DIR)" --sdk "$(SDK_DIR)"
	+$(PYTHON) tools/sdk_guest_test.py --build-dir "$(BUILD_DIR)" --uefi --bash-tools --pipe-benchmark \
	  --vcpu-pins "$(USERLAND_BENCH_VCPUS)" --helper-cpus "$(USERLAND_BENCH_HELPERS)" \
	  $(if $(JOBSERVER_TEST_MAKE),--jobserver-make "$(JOBSERVER_TEST_MAKE)")

.PHONY: test-terminal-tools test-terminal-tools-uefi
test-terminal-tools test-terminal-tools-uefi: sdk
	+$(PYTHON) tools/ports.py stage --exact --port wave4-smoke --build-dir "$(BUILD_DIR)" --sdk "$(SDK_DIR)"
	+$(PYTHON) tools/sdk_guest_test.py --build-dir "$(BUILD_DIR)" --terminal-tools $(if $(filter %-uefi,$@),--uefi)

# Both paths execute the actual packaged profile in Tunix, never on Linux.
.PHONY: test-coreutils test-coreutils-uefi
test-coreutils: sdk
	+$(PYTHON) tools/ports.py test --port coreutils --build-dir "$(BUILD_DIR)" --sdk "$(SDK_DIR)"
test-coreutils-uefi: sdk
	+$(PYTHON) tools/ports.py stage --exact --port coreutils --port coreutils-smoke --build-dir "$(BUILD_DIR)" --sdk "$(SDK_DIR)"
	+$(PYTHON) tools/sdk_guest_test.py --build-dir "$(BUILD_DIR)" --coreutils --uefi

.PHONY: test-userland-tools test-userland-tools-uefi
test-userland-tools test-userland-tools-uefi: sdk
	+$(PYTHON) tools/ports.py stage --exact --port wave3-smoke --build-dir "$(BUILD_DIR)" --sdk "$(SDK_DIR)"
	+$(PYTHON) tools/sdk_guest_test.py --build-dir "$(BUILD_DIR)" --utilities $(if $(filter %-uefi,$@),--uefi)

# Select pins for the current host; the defaults below describe the 9950X only.
USERLAND_BENCH_VCPUS ?= 1,2
USERLAND_BENCH_HELPERS ?= 0,8,16,24
.PHONY: benchmark-userland userland-benchmark-run
benchmark-userland:
	+$(MAKE) userland-benchmark-run LTO_DEFAULT=1 SELF_TESTS=0 SCHED_DEBUG=0 PERF_TESTS=0
userland-benchmark-run: sdk
	+$(PYTHON) tools/ports.py stage --exact --port wave3-smoke --build-dir "$(BUILD_DIR)" --sdk "$(SDK_DIR)"
	+$(PYTHON) tools/sdk_guest_test.py --build-dir "$(BUILD_DIR)" --utilities-benchmark \
	  --vcpu-pins "$(USERLAND_BENCH_VCPUS)" --helper-cpus "$(USERLAND_BENCH_HELPERS)"

.PHONY: test-vim test-vim-uefi
test-vim test-vim-uefi: sdk
	+$(PYTHON) tools/ports.py stage --exact --port vim-smoke --build-dir "$(BUILD_DIR)" --sdk "$(SDK_DIR)"
	+$(PYTHON) tools/sdk_guest_test.py --build-dir "$(BUILD_DIR)" --vim $(if $(filter %-uefi,$@),--uefi)

.PHONY: test-https test-https-uefi
test-https test-https-uefi: sdk
	+$(PYTHON) tools/ports.py stage --exact --port wave6-smoke --build-dir "$(BUILD_DIR)" --sdk "$(SDK_DIR)"
	+$(PYTHON) tools/sdk_guest_test.py --build-dir "$(BUILD_DIR)" --https-tools $(if $(filter %-uefi,$@),--uefi) $(if $(filter 1,$(HTTPS_INTERNET)),--https-internet) $(if $(filter 1,$(HTTPS_BENCHMARK)),--https-benchmark)

.PHONY: benchmark-https
benchmark-https:
	+$(MAKE) test-https HTTPS_BENCHMARK=1 LTO_DEFAULT=1 SELF_TESTS=0 SCHED_DEBUG=0 PERF_TESTS=0

.PHONY: test-wave7-tools test-wave7-tools-uefi
test-wave7-tools test-wave7-tools-uefi: sdk
	+$(PYTHON) tools/ports.py stage --exact --port wave7-smoke --build-dir "$(BUILD_DIR)" --sdk "$(SDK_DIR)"
	+$(PYTHON) tools/sdk_guest_test.py --build-dir "$(BUILD_DIR)" --wave7-tools $(if $(filter %-uefi,$@),--uefi)

STORAGE_TEST_TRANSPORT ?= ahci
STORAGE_TEST_VENDOR ?= $(IOMMU_TEST_VENDOR)
.PHONY: test-storage-tools test-storage-tools-uefi
test-storage-tools test-storage-tools-uefi: sdk
	+$(PYTHON) tools/ports.py stage --exact --port storage-smoke --build-dir "$(BUILD_DIR)" --sdk "$(SDK_DIR)"
	+$(PYTHON) tools/sdk_guest_test.py --build-dir "$(BUILD_DIR)" --storage-tools --transport "$(STORAGE_TEST_TRANSPORT)" --vendor "$(STORAGE_TEST_VENDOR)" $(if $(filter %-uefi,$@),--uefi)

.PHONY: test-tpkg-tools test-tpkg-tools-uefi
test-tpkg-tools test-tpkg-tools-uefi: sdk
	+$(PYTHON) tools/ports.py stage --exact --port tpkg-smoke --build-dir "$(BUILD_DIR)" --sdk "$(SDK_DIR)"
	+$(PYTHON) tools/sdk_guest_test.py --build-dir "$(BUILD_DIR)" --tpkg-tools $(if $(filter %-uefi,$@),--uefi)

# Exercise crash boundaries in the production replay function, using a disposable
# user namespace for the installer's root-owned destination checks.
.PHONY: test-tpkg-fences
test-tpkg-fences:
	unshare -Ur $(PYTHON) tests/tpkg/fences.py

# Linux-hosted tools and target libraries live outside the wrapper SDK.
GNU_CROSS_DIR ?= $(abspath $(BUILD_DIR)/gnu-cross)
GNU_TARGET := x86_64-unknown-tunix
GNU_PREFIX := $(GNU_CROSS_DIR)/prefix
GNU_CROSS_PATH := $(GNU_PREFIX)/bin:$(PATH)
# Autoconf caches and generated Makefiles contain absolute source paths.
# Changing the prepared tree must select a corresponding object directory.
GNU_AS_OBJ = $(GNU_CROSS_DIR)/objects/$(notdir $(file <$(GNU_CROSS_DIR)/binutils.source))
GNU_CC_OBJ = $(GNU_CROSS_DIR)/objects/$(notdir $(file <$(GNU_CROSS_DIR)/gcc.source))
GNU_SEED_OBJ = $(GNU_CROSS_DIR)/objects/$(notdir $(file <$(GNU_CROSS_DIR)/gcc-native.source))
GNU_CONFIG := --target=$(GNU_TARGET) --prefix=$(GNU_PREFIX) --with-sysroot=$(GNU_PREFIX)/sysroot
GNU_CC_CONFIG := --enable-languages=c,c++ --enable-threads=posix --enable-shared --disable-bootstrap \
  --disable-multilib --disable-nls --disable-libsanitizer --disable-libquadmath --disable-libgomp \
  --disable-libssp --disable-libvtv --disable-libstdcxx-pch --disable-symvers --disable-gnu-unique-object \
  --enable-initfini-array --enable-cet --with-arch=x86-64-v3

$(GNU_CROSS_DIR)/binutils.source: tools/toolchain_source.py ports/binutils/package.json $(wildcard ports/binutils/patches/*)
	@mkdir -p "$(@D)"
	$(PYTHON) tools/toolchain_source.py binutils "$(@D)" "$@"

$(GNU_CROSS_DIR)/gcc.source: tools/toolchain_source.py toolchain/patches/gcc-15.2.0.patch \
  ports/gmp/package.json ports/mpfr/package.json ports/mpc/package.json
	@mkdir -p "$(@D)"
	$(PYTHON) tools/toolchain_source.py gcc "$(@D)" "$@"

$(GNU_CROSS_DIR)/binutils.installed: $(GNU_CROSS_DIR)/binutils.source mk/ports.mk
	@mkdir -p "$(GNU_AS_OBJ)"
	cd "$(GNU_AS_OBJ)" && "$$(cat "$<")/configure" $(GNU_CONFIG) \
	  --disable-nls --disable-gdb --disable-gprofng --disable-sim --disable-werror
	+$(MAKE) -C "$(GNU_AS_OBJ)"
	+$(MAKE) -C "$(GNU_AS_OBJ)" install
	@touch "$@"

.PHONY: gnu-cross
gnu-cross: $(GNU_CROSS_DIR)/binutils.installed $(GNU_CROSS_DIR)/gcc.source sdk
	+$(PYTHON) tools/ports.py build --port libm --port libm-dev --build-dir "$(BUILD_DIR)" --sdk "$(SDK_DIR)"
	@mkdir -p "$(GNU_PREFIX)/sysroot" "$(GNU_CC_OBJ)"
	cp -a "$(SDK_DIR)/sysroot/." "$(GNU_PREFIX)/sysroot/"
	cp -a "$(BUILD_DIR)/packages/libm/root/." "$(GNU_PREFIX)/sysroot/"
	cp -a "$(BUILD_DIR)/packages/libm-dev/root/." "$(GNU_PREFIX)/sysroot/"
	cd "$(GNU_CC_OBJ)" && "$$(cat "$(GNU_CROSS_DIR)/gcc.source")/configure" \
	  $(GNU_CONFIG) $(GNU_CC_CONFIG)
	+PATH="$(GNU_CROSS_PATH)" $(MAKE) -C "$(GNU_CC_OBJ)" all-gcc
	+PATH="$(GNU_CROSS_PATH)" $(MAKE) -C "$(GNU_CC_OBJ)" install-gcc
	+PATH="$(GNU_CROSS_PATH)" $(MAKE) -C "$(GNU_CC_OBJ)" all-target-libgcc
	+PATH="$(GNU_CROSS_PATH)" $(MAKE) -C "$(GNU_CC_OBJ)" install-target-libgcc
	+PATH="$(GNU_CROSS_PATH)" $(MAKE) -C "$(GNU_CC_OBJ)" all-target-libstdc++-v3
	+PATH="$(GNU_CROSS_PATH)" $(MAKE) -C "$(GNU_CC_OBJ)" install-target-libstdc++-v3

$(GNU_CROSS_DIR)/gcc-native.source: tools/toolchain_source.py toolchain/patches/gcc-15.2.0.patch
	@mkdir -p "$(@D)"
	$(PYTHON) tools/toolchain_source.py gcc-native "$(@D)" "$@"

.PHONY: gnu-seed gnu-packages
GNU_SEED_INPUTS := libgmp-dev libmpfr-dev libmpc-dev zlib1g zlib1g-dev zstd
gnu-seed: gnu-cross $(GNU_CROSS_DIR)/gcc-native.source
	+$(PYTHON) tools/ports.py build $(foreach dep,$(GNU_SEED_INPUTS),--port $(dep)) --build-dir "$(BUILD_DIR)" --sdk "$(SDK_DIR)"
	@for dep in $(GNU_SEED_INPUTS); do cp -a "$(BUILD_DIR)/packages/$$dep/root/usr/." "$(GNU_PREFIX)/sysroot/usr/" || exit; done
	@mkdir -p "$(GNU_SEED_OBJ)"
	cd "$(GNU_SEED_OBJ)" && PATH="$(GNU_CROSS_PATH)" CC="$(GNU_TARGET)-gcc" CXX="$(GNU_TARGET)-g++" \
	  AR="$(GNU_TARGET)-ar" RANLIB="$(GNU_TARGET)-ranlib" CC_FOR_BUILD="$(HOST_CC)" CXX_FOR_BUILD="$(HOST_CXX)" \
	  "$$(cat "$(GNU_CROSS_DIR)/gcc-native.source")/configure" --build="$$($(HOST_CC) -dumpmachine)" \
	  --host="$(GNU_TARGET)" --target="$(GNU_TARGET)" --prefix=/usr --libexecdir=/usr/libexec $(GNU_CC_CONFIG) \
	  $(foreach dep,gmp mpfr mpc,--with-$(dep)="$(GNU_PREFIX)/sysroot/usr") --with-system-zlib \
	  --with-build-time-tools="$(GNU_PREFIX)/$(GNU_TARGET)/bin"
	+PATH="$(GNU_CROSS_PATH)" $(MAKE) -C "$(GNU_SEED_OBJ)" all-gcc all-lto-plugin
	+PATH="$(GNU_CROSS_PATH)" $(MAKE) -C "$(GNU_SEED_OBJ)" DESTDIR="$(GNU_CROSS_DIR)/seed-install" install-gcc install-lto-plugin
	$(PYTHON) tools/toolchain_products.py "$(GNU_PREFIX)" "$(GNU_CROSS_DIR)/seed-install" "$(GNU_CROSS_DIR)/products" "$$(cat "$(GNU_CROSS_DIR)/gcc-native.source")"

gnu-packages: gnu-seed
	+GNU_PRODUCTS="$(GNU_CROSS_DIR)/products" $(PYTHON) tools/ports.py build --port gcc --port make --build-dir "$(BUILD_DIR)" --sdk "$(SDK_DIR)"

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
	+$(PYTHON) tools/sdk_guest_test.py --build-dir "$(BUILD_DIR)" --toolchain-root "$(GNU_DEV_DIR)/ports-root"

test-gnu-target: sdk
	+$(PYTHON) tools/toolchain_probe.py --build-dir "$(BUILD_DIR)" --prefix "$(GNU_PREFIX)" --output "$(GNU_DEV_DIR)/probes"
	+$(PYTHON) tools/sdk_guest_test.py --build-dir "$(BUILD_DIR)" --toolchain-probes "$(GNU_DEV_DIR)/probes"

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
	+$(PYTHON) tools/sdk_guest_test.py --build-dir "$(BUILD_DIR)" --maintainer-tools --toolchain-root "$(GNU_DEV_DIR)/maintainer/ports-root"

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
	+$(PYTHON) tools/sdk_guest_test.py --build-dir "$(BUILD_DIR)" --compiler-install --toolchain-root "$(GNU_DEV_DIR)/install-test/ports-root"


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
	+$(PYTHON) tools/sdk_guest_test.py --build-dir "$(BUILD_DIR)" --cache-scale "$(CACHE_SCALE_MIB)"

.PHONY: test-cmake benchmark-compile
test-cmake benchmark-compile: sdk
	@mkdir -p "$(GNU_DEV_DIR)/cmake"
	+GNU_PRODUCTS="$(GNU_CROSS_DIR)/products" $(PYTHON) tools/tpkg.py lock create --build-dir "$(BUILD_DIR)" \
	  --sdk "$(SDK_DIR)" "$(GNU_DEV_DIR)/cmake/packages.lock" $(GNU_DEV_PORTS) cmake libarchive zstd gzip
	$(PYTHON) tools/tpkg.py lock stage --build-dir "$(GNU_DEV_DIR)/cmake" --sdk "$(SDK_DIR)" "$(GNU_DEV_DIR)/cmake/packages.lock"
	+$(PYTHON) tools/sdk_guest_test.py --build-dir "$(BUILD_DIR)" --toolchain-root "$(GNU_DEV_DIR)/cmake/ports-root" --cmake-source $(if $(filter benchmark-compile,$@),--compile-matrix)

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
.PHONY: benchmark-apps
benchmark-apps:
	+GNU_PRODUCTS="$(or $(GNU_PRODUCTS),$(GNU_CROSS_DIR)/products)" $(MAKE) ports-stage BUILD_DIR="$(APP_BENCH_DIR)" LTO_DEFAULT=1 SELF_TESTS=0 SCHED_DEBUG=0 PORTS="$(APP_BENCH_PORTS)"
	+$(PYTHON) tools/app_benchmark.py --build-dir "$(APP_BENCH_DIR)" --samples "$(APP_BENCH_SAMPLES)" --workers "$(APP_BENCH_WORKERS)" $(foreach port,$(APP_BENCH_PORTS),--package $(port)) \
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
driver-sign: $(DRIVER_TRUST_DIR)/release.der $(addprefix $(BUILD_DIR)/userspace/,edu-drv.elf virtio-net-drv.elf e1000e-drv.elf rtl8169-drv.elf virtio-gpu-drv.elf intel-gpu-drv.elf)
	@test -n "$(DRIVER_SIGN_KEY)" || { echo "set DRIVER_SIGN_KEY to an Ed25519 private key" >&2; exit 1; }
	@mkdir -p "$(DRIVER_SIGN_DIR)"
	@set -e; export TUNIX_DRIVER_SDK="$(DRIVER_CONTRACT_DIR)"; \
	trusted=$$(mktemp); trap 'rm -f "$$trusted"' EXIT; \
	openssl pkey -in "$(DRIVER_SIGN_KEY)" -pubout -outform DER -out "$$trusted"; \
	cmp "$$trusted" "$(DRIVER_TRUST_DIR)/release.der"; \
	for spec in 'edu-drv edu 1234:11e8' 'e1000e-drv nic 8086:10d3' 'virtio-net-drv nic 1af4:1041' \
	            'rtl8169-drv nic 10ec:8168' 'virtio-gpu-drv gpu 1af4:1050' \
	            'intel-gpu-drv gpu 8086:46d0,8086:46d1,8086:46d2,8086:46d3,8086:46d4'; do \
	  set -- $$spec; data/driver-sdk/driverctl sign "$(DRIVER_SIGN_KEY)" \
	    "$(BUILD_DIR)/userspace/$$1.elf" "$$1" "$$2" "$$3" "$(DRIVER_SIGN_DIR)/$$1.record"; \
	done

# Reuse a populated native toolchain root; never bootstrap GCC for this test.
DRIVER_TEST_ROOT ?= $(DEMO_BUILD_DIR)
.PHONY: test-driver-sdk
test-driver-sdk: driver-sdk-package
	+$(MAKE) disk root-programs BUILD_DIR="$(BUILD_DIR)/driver-test" ROOT_DISK=1 ROOT_TRANSPORT=ahci \
	  ROOT_BOOT_TEST=1 BUSYBOX=1 BASH=0 SELF_TESTS=0 SCHED_DEBUG=0
	$(PYTHON) tools/driver_sdk_fixture.py "$(DRIVER_TEST_ROOT)" "$(BUILD_DIR)/driver-test" \
	  "$(BUILD_DIR)/driver-packages/tunix-driver-dev-$(TUNIX_BASE_VERSION).tpkg"

.PHONY: test-driver-contract
test-driver-contract: driver-sign
	$(HOST_CXX) -std=c++20 -Iinclude -Ikernel/include tests/driver-sdk/contract.cpp -o "$(DRIVER_SIGN_DIR)/contract-test"
	@set -e; for spec in 'edu-drv edu' 'virtio-net-drv virtio-net' 'e1000e-drv e1000e' 'rtl8169-drv rtl8169' 'virtio-gpu-drv virtio-gpu' 'intel-gpu-drv intel-gpu'; do \
	  set -- $$spec; "$(DRIVER_SIGN_DIR)/contract-test" "$(BUILD_DIR)/userspace/$$1.elf" "$(DRIVER_CONTRACT_DIR)/$$2.json"; \
	done
root-programs: driver-sign

.PHONY: test-disk-drivers
test-disk-drivers:
	+$(MAKE) disk root-programs BUILD_DIR="$(BUILD_DIR)/disk-driver" ROOT_DISK=1 ROOT_TRANSPORT=ahci \
	  ROOT_BOOT_TEST=1 BUSYBOX=1 BASH=0 SELF_TESTS=0 SCHED_DEBUG=0
	$(PYTHON) tools/disk_driver_fixture.py "$(abspath $(BUILD_DIR)/disk-driver)" "$(abspath $(BUILD_DIR)/disk-driver-results)"
