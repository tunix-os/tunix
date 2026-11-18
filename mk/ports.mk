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
PORTS ?= $(if $(filter demo,$(MAKECMDGOALS)),coreutils zlib bzip2 xz gzip tar grep sed diffutils findutils which ncurses readline bc bash zsh vim openssl ca-certificates curl wget less ed util-linux tpkg,)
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
test-sdk-tools: sdk
	$(PYTHON) tests/sdk_test.py --sdk "$(SDK_DIR)"
test-sdk test-sdk-uefi test-compression-pressure: sdk
	+$(PYTHON) tools/ports.py stage --exact --port sdk-smoke --build-dir "$(BUILD_DIR)" --sdk "$(SDK_DIR)"
	+$(PYTHON) tools/sdk_guest_test.py --build-dir "$(BUILD_DIR)" $(if $(filter %-uefi,$@),--uefi) $(if $(filter test-compression-pressure,$@),--pressure)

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
	+$(PYTHON) tools/sdk_guest_test.py --build-dir "$(BUILD_DIR)" --https-tools $(if $(filter %-uefi,$@),--uefi) $(if $(filter 1,$(HTTPS_INTERNET)),--https-internet) $(if $(filter 1,$(HTTPS_BENCHMARK)),--https-benchmark) $(if $(filter 1,$(USER_TEST_CPU_PM)),--https-cpu-pm)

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
