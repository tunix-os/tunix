# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

# Destructive utility tests use fresh NVMe namespaces, never host devices.
FS_PORT_TEST_DIR := $(BUILD_DIR)/fs-port-tests
FS_PORT_TEST_fat := dosfstools util-linux vim diffutils tar coreutils grep sed
.PHONY: test-dosfstools
test-dosfstools: sdk
	@mkdir -p "$(FS_PORT_TEST_DIR)/fat"
	+$(PYTHON) tools/tpkg.py lock create --build-dir "$(BUILD_DIR)" --sdk "$(SDK_DIR)" "$(FS_PORT_TEST_DIR)/fat/packages.lock" $(FS_PORT_TEST_fat)
	$(PYTHON) tools/tpkg.py lock stage --build-dir "$(FS_PORT_TEST_DIR)/fat" --sdk "$(SDK_DIR)" "$(FS_PORT_TEST_DIR)/fat/packages.lock"
	+$(PYTHON) tools/fs_ports_test.py fat --build-dir "$(BUILD_DIR)" --overlay "$(FS_PORT_TEST_DIR)/fat/ports-root"

.PHONY: test-e2fsprogs test-ext4-tools test-grub-install
test-ext4-tools: $(FS_PORT_TEST_DIR)/extent-stress $(FS_PORT_TEST_DIR)/extent-stress-host \
                 $(FS_PORT_TEST_DIR)/namespace-stress
$(FS_PORT_TEST_DIR)/extent-stress $(FS_PORT_TEST_DIR)/namespace-stress: $(FS_PORT_TEST_DIR)/%: tests/fs-ports/%.c sdk
	@mkdir -p "$(@D)"
	"$(SDK_DIR)/bin/x86_64-unknown-tunix-cc" -O2 -Wall -Wextra -Werror -static -o "$@" "$<"

$(FS_PORT_TEST_DIR)/extent-stress-host: tests/fs-ports/extent-stress.c
	@mkdir -p "$(@D)"
	$(HOST_CC) -O2 -Wall -Wextra -Werror -o "$@" "$<"

test-e2fsprogs test-ext4-tools: sdk
	@mkdir -p "$(FS_PORT_TEST_DIR)/$@"
	+$(PYTHON) tools/tpkg.py lock create --build-dir "$(BUILD_DIR)" --sdk "$(SDK_DIR)" "$(FS_PORT_TEST_DIR)/$@/packages.lock" \
	  e2fsprogs util-linux coreutils grep
	$(PYTHON) tools/tpkg.py lock stage --build-dir "$(FS_PORT_TEST_DIR)/$@" --sdk "$(SDK_DIR)" "$(FS_PORT_TEST_DIR)/$@/packages.lock"
	+$(PYTHON) tools/fs_ports_test.py $(if $(filter test-ext4-tools,$@),ext4,ext2) --build-dir "$(BUILD_DIR)" --overlay "$(FS_PORT_TEST_DIR)/$@/ports-root"

# Exercise a full packaged demo installation. Replay its external lock into
# an independent source tree so the fixture also verifies binary-only setup.
# Use the guest's own SDK for both the replay and its embedded runtime. LTO
# debug information can differ between otherwise equivalent build directories.
FS_INSTALL_VM := $(abspath $(BUILD_DIR)/fs-install-vm)
FS_INSTALL_PREBUILTS := $(FS_PORT_TEST_DIR)/test-grub-install/prebuilts
test-grub-install:
	+$(MAKE) demo-prebuilts DEMO_BUILD_DIR="$(FS_INSTALL_VM)" DEMO_PREBUILTS="$(FS_INSTALL_PREBUILTS)" \
	  DEMO_BUILD_OPTIONS="ROOT_DISK=1 ROOT_TRANSPORT=nvme BUSYBOX=1 BASH=0 SELF_TESTS=0 SCHED_DEBUG=0 LTO_DEFAULT=1"
	@mkdir -p "$(FS_PORT_TEST_DIR)/$@"
	TPKG_CACHE_DIR="$(FS_INSTALL_PREBUILTS)" $(PYTHON) tools/tpkg.py lock stage --build-dir "$(FS_PORT_TEST_DIR)/$@" --sdk "$(FS_INSTALL_VM)/sdk" "$(FS_INSTALL_PREBUILTS)/demo.lock"
	+$(PYTHON) tools/fs_ports_test.py install --install-fs "$(ROOT_FS)" --build-dir "$(BUILD_DIR)" --overlay "$(FS_PORT_TEST_DIR)/$@/ports-root"

# Exercise the image's own embedded checkers against dirty disposable volumes.
.PHONY: test-boot-fsck test-boot-fsck-uefi
test-boot-fsck test-boot-fsck-uefi: root-test-images
	$(PYTHON) tools/ahci_test.py --vendor "$(IOMMU_TEST_VENDOR)" --profile root --root-fs "$(ROOT_FS)" --nic --mount-fs --boot-fsck \
	  --executables "$(BUILD_DIR)/root-test/userspace" $(if $(filter %-uefi,$@),--uefi,) \
	  --ovmf-code "$(OVMF_CODE)" --ovmf-vars "$(OVMF_VARS)" \
	  --disk "$(BUILD_DIR)/root-test/images/tunix$(if $(filter %-uefi,$@),-uefi).img" --output "$(BUILD_DIR)/root-test/fsck-results"

.PHONY: test-ext4-root test-ext4-root-uefi
test-ext4-root test-ext4-root-uefi: root-test-images $(BUILD_DIR)/tests/ext4_test
	$(PYTHON) tools/ext4_root_test.py $(if $(filter 1,$(EXT4_KEEP_IMAGES)),--keep-images) --test "$(BUILD_DIR)/tests/ext4_test" --vendor "$(IOMMU_TEST_VENDOR)" \
	  --executables "$(BUILD_DIR)/root-test/userspace" $(if $(filter %-uefi,$@),--uefi,) \
	  --ovmf-code "$(OVMF_CODE)" --ovmf-vars "$(OVMF_VARS)" \
	  --disk "$(BUILD_DIR)/root-test/images/tunix$(if $(filter %-uefi,$@),-uefi).img" --output "$(BUILD_DIR)/root-test/ext4-results"

# Requires a readable local Linux kernel and its matching modules or a built-in kernel.
.PHONY: test-ext4-linux
test-ext4-linux: root-test-images $(BUILD_DIR)/tests/ext4_test
	$(PYTHON) tools/ext4_linux_test.py --vendor "$(IOMMU_TEST_VENDOR)" \
	  --executables "$(BUILD_DIR)/root-test/userspace" --test "$(BUILD_DIR)/tests/ext4_test" \
	  --disk "$(BUILD_DIR)/root-test/images/tunix.img" --output "$(BUILD_DIR)/ext4-linux" \
	  $(if $(filter 1,$(STORAGE_PEER_BUILTIN)),--builtin-kernel) $(if $(STORAGE_PEER_KERNEL),--kernel "$(STORAGE_PEER_KERNEL)")
