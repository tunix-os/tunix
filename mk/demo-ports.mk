DEMO_PORTS := coreutils zlib bzip2 xz gzip tar grep sed diffutils findutils which tree ncurses readline bc bash zsh vim openssl ca-certificates curl wget less ed util-linux tpkg gcc make htop cmake dosfstools e2fsprogs grub runit cronie
DEMO_PORTS += tzdata openssh
DEMO_PREBUILTS ?= $(or $(XDG_DATA_HOME),$(HOME)/.local/share)/tunix/prebuilts/demo
.PHONY: demo-prebuilts demo-offline
demo-prebuilts:
	+$(MAKE) boot-checkers BUILD_DIR="$(DEMO_BUILD_DIR)" $(DEMO_BUILD_OPTIONS)
	+GNU_PRODUCTS="$(GNU_CROSS_DIR)/products" $(PYTHON) tools/tpkg.py lock create --build-dir "$(DEMO_BUILD_DIR)" --sdk "$(abspath $(DEMO_BUILD_DIR))/sdk" "$(DEMO_BUILD_DIR)/demo.lock" $(DEMO_PORTS)
	$(PYTHON) tools/tpkg.py lock export --directory "$(DEMO_PREBUILTS)" "$(DEMO_BUILD_DIR)/demo.lock"
	$(PYTHON) tools/tpkg.py lock export --directory "$(DEMO_PREBUILTS)" "$(DEMO_BUILD_DIR)/boot-checkers/boot-checkers.lock"

demo-offline:
	+$(MAKE) demo TPKG_CACHE_DIR="$(DEMO_PREBUILTS)" TPKG_LOCK="$(DEMO_PREBUILTS)/demo.lock" BOOT_CHECKERS_LOCK="$(DEMO_PREBUILTS)/boot-checkers.lock"

.PHONY: test-htop test-htop-uefi
test-htop test-htop-uefi: sdk
	+$(PYTHON) tools/ports.py stage --port htop $(if $(filter %-uefi,$@),--port less) --build-dir "$(BUILD_DIR)" --sdk "$(SDK_DIR)"
	+$(PYTHON) tools/sdk_guest_test.py --build-dir "$(BUILD_DIR)" --htop $(if $(filter %-uefi,$@),--uefi)

.PHONY: test-daemons test-daemons-uefi
test-daemons test-daemons-uefi: sdk busybox-root-images
	+$(PYTHON) tools/daemon_fixture.py --build-dir "$(BUILD_DIR)" --sdk "$(SDK_DIR)" \
	  --vendor "$(IOMMU_TEST_VENDOR)" --transport "$(ROOT_TRANSPORT)" $(if $(filter %-uefi,$@),--uefi)
