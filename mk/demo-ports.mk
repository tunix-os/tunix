# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

DEMO_PORTS := coreutils zlib1g-dev bzip2 libbz2-dev xz-utils liblzma-dev gzip tar \
	grep sed gawk diffutils findutils which tree mandoc tunix-manpages libncurses-dev libreadline-dev bc bash zsh vim \
	openssl libssl-dev openssl-provider-legacy ca-certificates curl libcurl4-openssl-dev libnghttp2-dev wget \
	less ed util-linux libblkid-dev libfdisk-dev libsmartcols-dev uuid-dev \
	tpkg gcc make htop cmake dosfstools e2fsprogs grub runit cronie
DEMO_PORTS += tzdata openssh tunix-compositor tunix-desktop waybar tvvt-shell tunix-appearance libpng-dev libfreetype-dev
DEMO_PORTS += mesa-dev fonts
DEMO_PORTS += $(LLVM_PORTS)
# TVVT stays a Wayland session. The first local X client starts Xwayland.
DEMO_PORTS += xauth xdpyinfo xrandr xprop xev x11perf mesa-utils xterm xclock xeyes
DEMO_PORTS += libx11-dev libx11-xcb-dev libxext-dev libxfixes-dev libxrender-dev libxrandr-dev \
	libxcursor-dev libxft-dev libxi-dev libxinerama-dev libxtst-dev libxaw7-dev libxpm-dev \
	libxcb-shm0-dev libxcb-randr0-dev libxcb-xinput0-dev libxcb-xkb1-dev libxcb-present0-dev \
	libxcb-ewmh-dev libxcb-icccm4-dev libwlroots-0.20-dev libxkbcommon-x11-dev libxkbfile-dev \
	libxfont-dev libxcvt-dev libxshmfence-dev
DEMO_PORTS += autoconf automake bison libbison-dev flex libfl-dev libtool libltdl-dev m4 patch perl pkgconf texinfo
DEMO_PORTS += libgmp-dev libarchive-dev libsolv-dev libmpc-dev libmpfr-dev sqlite3 libsqlite3-dev zstd libcrypt-dev
DEMO_PORTS += coreutils-doc gawk-doc m4-doc patch-doc binutils-doc sqlite-doc pkgconf-doc e2fsprogs-doc
DEMO_PORTS += inotify-tools libinotifytools0-dev
DEMO_PORTS += libasound2-dev alsa-utils libsdl2-dev libsdl2-mixer-dev
DEMO_PORTS += pipewire-audio pipewire-jack-dev libpipewire-0.3-dev libpulse-dev pulseaudio-utils libsndfile1-dev
DEMO_PORTS += chocolate-doom dbus dbus-user-session libdbus-1-dev udisks2 libudev-dev
DEMO_PORTS += xdg-user-dirs desktop-file-utils shared-mime-info adwaita-icon-theme gsettings-desktop-schemas-dev
DEMO_PORTS += libdconf-dev dconf-cli dconf-gsettings-backend gvfs gvfs-backends gvfs-tunix-volume-monitor
DEMO_PORTS += gvfs-sftp fuse3 libfuse3-dev fuse-archive sshfs
DEMO_PORTS += pcmanfm-qt pcmanfm-qt-l10n tvvt-menu geany tunix-xdg-utils tunix-qt-theme
DEMO_PORTS += libfm-qt6-dev libexif-dev qt6-l10n-tools lxqt2-build-tools
# Select the native tools as packages. Only the explicit rust-packages
# target can bootstrap them, even when the image has a cold package cache.
DEMO_PORTS += libllvm21 llvm-21-dev libstd-rust-1.94 libstd-rust-dev rustc cargo \
	rustfmt rust-clippy tunix-rust-dev ripgrep
# Keep this large port opt-in. A normal demo never depends on the Mozilla
# build tools or the cross Rust compiler.
ifeq ($(FIREFOX),1)
DEMO_PORTS += firefox-esr
endif
# Keep the racing game and its separate asset archive opt-in.
ifeq ($(SUPERTUXKART),1)
DEMO_PORTS += supertuxkart
endif
# Repackage saved guest-built tools when the demo uses a different LTO profile.
export GNU_NATIVE_BUILD ?= $(abspath build)
DEMO_PREBUILTS ?= $(or $(XDG_DATA_HOME),$(HOME)/.local/share)/tunix/prebuilts/demo
.PHONY: demo-prebuilts demo-offline
demo-prebuilts:
	+$(MAKE) boot-checkers BUILD_DIR="$(DEMO_BUILD_DIR)" $(DEMO_BUILD_OPTIONS)
	+GNU_PRODUCTS="$(GNU_CROSS_DIR)/products" $(PYTHON) tools/tpkg.py lock create --runtime-only $(TPKG_SELECTION_FLAGS) \
	  --build-dir "$(DEMO_BUILD_DIR)" --sdk "$(abspath $(DEMO_BUILD_DIR))/sdk" "$(DEMO_BUILD_DIR)/demo.lock" $(DEMO_PORTS)
	+$(PYTHON) tools/tpkg.py lock create --runtime-only $(TPKG_SELECTION_FLAGS) \
	  --build-dir "$(DEMO_BUILD_DIR)/dns-libs" --sdk "$(abspath $(DEMO_BUILD_DIR))/sdk" \
	  "$(DEMO_BUILD_DIR)/dns-libs/dns-libs.lock" $(DNS_PORTS)
	$(PYTHON) tools/tpkg.py lock export --directory "$(DEMO_PREBUILTS)" "$(DEMO_BUILD_DIR)/dns-libs/dns-libs.lock"
	$(PYTHON) tools/tpkg.py lock export --directory "$(DEMO_PREBUILTS)" "$(DEMO_BUILD_DIR)/demo.lock"
	$(PYTHON) tools/tpkg.py lock export --directory "$(DEMO_PREBUILTS)" "$(DEMO_BUILD_DIR)/boot-checkers/boot-checkers.lock"

demo-offline:
	+$(MAKE) demo TPKG_BINARY_ONLY=1 TPKG_CACHE_DIR="$(DEMO_PREBUILTS)" TPKG_LOCK="$(DEMO_PREBUILTS)/demo.lock" \
	  DNS_LIBS_LOCK="$(DEMO_PREBUILTS)/dns-libs.lock" BOOT_CHECKERS_LOCK="$(DEMO_PREBUILTS)/boot-checkers.lock"

.PHONY: test-htop test-htop-uefi
test-htop test-htop-uefi: sdk
	+$(PYTHON) tools/ports.py stage --port htop --port libncurses-dev $(if $(filter %-uefi,$@),--port less) --build-dir "$(BUILD_DIR)" --sdk "$(SDK_DIR)"
	+$(PYTHON) tools/sdk_guest_test.py --build-dir "$(BUILD_DIR)" --htop $(if $(filter %-uefi,$@),--uefi)

.PHONY: test-daemons test-daemons-uefi
test-daemons test-daemons-uefi: sdk busybox-root-images
	+$(PYTHON) tools/daemon_fixture.py --build-dir "$(BUILD_DIR)" --sdk "$(SDK_DIR)" \
	  --vendor "$(IOMMU_TEST_VENDOR)" --transport "$(ROOT_TRANSPORT)" $(if $(filter %-uefi,$@),--uefi)
