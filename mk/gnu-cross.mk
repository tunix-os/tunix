# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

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

$(GNU_CROSS_DIR)/binutils.installed: $(GNU_CROSS_DIR)/binutils.source mk/gnu-cross.mk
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
