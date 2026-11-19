# Destructive utility tests use fresh NVMe namespaces, never host devices.
FS_PORT_TEST_DIR := $(BUILD_DIR)/fs-port-tests
FS_PORT_TEST_fat := dosfstools util-linux vim diffutils tar coreutils grep sed
.PHONY: test-dosfstools
test-dosfstools: sdk
	@mkdir -p "$(FS_PORT_TEST_DIR)/fat"
	+$(PYTHON) tools/tpkg.py lock create --build-dir "$(BUILD_DIR)" --sdk "$(SDK_DIR)" "$(FS_PORT_TEST_DIR)/fat/packages.lock" $(FS_PORT_TEST_fat)
	$(PYTHON) tools/tpkg.py lock stage --build-dir "$(FS_PORT_TEST_DIR)/fat" --sdk "$(SDK_DIR)" "$(FS_PORT_TEST_DIR)/fat/packages.lock"
	+$(PYTHON) tools/fs_ports_test.py fat --build-dir "$(BUILD_DIR)" --overlay "$(FS_PORT_TEST_DIR)/fat/ports-root"

.PHONY: test-e2fsprogs test-grub-install
test-e2fsprogs: sdk
	@mkdir -p "$(FS_PORT_TEST_DIR)/$@"
	+$(PYTHON) tools/tpkg.py lock create --build-dir "$(BUILD_DIR)" --sdk "$(SDK_DIR)" "$(FS_PORT_TEST_DIR)/$@/packages.lock" \
	  e2fsprogs util-linux coreutils grep
	$(PYTHON) tools/tpkg.py lock stage --build-dir "$(FS_PORT_TEST_DIR)/$@" --sdk "$(SDK_DIR)" "$(FS_PORT_TEST_DIR)/$@/packages.lock"
	+$(PYTHON) tools/fs_ports_test.py ext2 --build-dir "$(BUILD_DIR)" --overlay "$(FS_PORT_TEST_DIR)/$@/ports-root"

# Exercise a full packaged demo installation. Replay its external lock into
# an independent source tree so the fixture also verifies binary-only setup.
test-grub-install: demo-prebuilts
	@mkdir -p "$(FS_PORT_TEST_DIR)/$@"
	TPKG_CACHE_DIR="$(DEMO_PREBUILTS)" $(PYTHON) tools/tpkg.py lock stage --build-dir "$(FS_PORT_TEST_DIR)/$@" --sdk "$(DEMO_BUILD_DIR)/sdk" "$(DEMO_PREBUILTS)/demo.lock"
	+$(PYTHON) tools/fs_ports_test.py install --build-dir "$(BUILD_DIR)" --overlay "$(FS_PORT_TEST_DIR)/$@/ports-root"
