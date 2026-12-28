# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

# Linux reference workloads run only in a disposable KVM guest.
LX_DIR := $(BUILD_DIR)/lx
LX_DESKTOP ?= $(LX_RENDER)
LX_TUNIX_BUILD ?= $(LX_DIR)/tunix
LX_LINUX_KERNEL ?= /boot/vmlinuz-$(shell uname -r)
LX_PYTHON ?= /usr/bin/python3.13
LX_CXXFLAGS := -std=c++20 -O2 -g -Wall -Wextra -Werror

$(LX_DIR)/runtime: private LX_CET := full
$(LX_DIR)/runtime-unmarked: private LX_CET := none
$(LX_DIR)/runtime-branch: private LX_CET := branch
LX_PROBES := $(addprefix $(LX_DIR)/,runtime runtime-unmarked runtime-branch)
$(LX_PROBES): tests/lx/runtime.cpp mk/lx.mk
	@mkdir -p "$(@D)"
	$(HOST_CXX) $(LX_CXXFLAGS) -fcf-protection=$(LX_CET) -mshstk -pthread "$<" -ldl -o "$@"

$(LX_DIR)/plugin.so: tests/lx/plugin.cpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) $(LX_CXXFLAGS) -fcf-protection=none -fPIC -shared "$<" -o "$@"

.PHONY: test-lx-linux
test-lx-linux: check-qemu lxqualify $(LX_PROBES) $(LX_DIR)/plugin.so
	"$(LX_DIR)/lxqualify" test --qemu "$(QEMU)" --kernel "$(LX_LINUX_KERNEL)" --python "$(LX_PYTHON)"

.PHONY: lxqualify test-lxqualify
lxqualify: $(LX_DIR)/lxqualify
$(LX_DIR)/lxqualify: tools/lx/qualify.py $(LX_DIR)/lx-elf
	ln -srf "$<" "$@"

$(LX_DIR)/lx-elf: tools/lx/inspect.cpp include/tunix/abi.h include/tunix/cpu_features.h include/tunix/elf_properties.hpp \
        include/tunix/image_layout.hpp include/tunix/linux_dependencies.hpp include/tunix/linux_elf.hpp include/tunix/loader_object.hpp include/tunix/tls_layout.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) $(LX_CXXFLAGS) -Iinclude "$<" -o "$@"

test-lxqualify: lxqualify $(LX_DIR)/runtime
	$(PYTHON) -B tests/lx/inspect_test.py "$(LX_DIR)/lxqualify"

# A Linux host compiler produces the fixture without a Tunix SDK or loader.
# A separate root keeps the ordinary disk-exec suite independent of host libc.a.
.PHONY: test-lx-tunix test-lx-tunix-uefi
$(LX_DIR)/performance: tests/lx/performance.cpp tests/lx/compare.hpp $(LX_DIR)/client.flags mk/lx.mk
	@mkdir -p "$(@D)"
	$(HOST_CXX) $(LX_CXXFLAGS) $(LX_CLIENT_FLAGS) -flto -pthread -fPIE -pie "$<" -ldl -o "$@"

test-lx-tunix test-lx-tunix-uefi: lx-runtime $(LX_DIR)/runtime-branch $(LX_DIR)/performance
	$(MAKE) $(subst test-lx-tunix,test-disk-exec,$@) BUILD_DIR="$(LX_TUNIX_BUILD)" \
	    LX_WORKER_TEST=1 LX_GLIBC="$(abspath $(LX_DIR)/gnu/obj)" \
	    LX_QUALIFY="$(abspath $(LX_DIR)/lxqualify)" LX_BRANCH="$(abspath $(LX_DIR)/runtime-branch)"

.PHONY: benchmark-lx benchmark-lx-uefi
benchmark-lx benchmark-lx-uefi:
	$(MAKE) $(subst benchmark-lx,test-lx-tunix,$@) LX_TUNIX_BUILD="$(LX_DIR)/benchmark" \
	    USER_LTO=1 KERNEL_LTO=1 LX_BENCHMARK=1
	$(PYTHON) -B tools/lx/compare.py --qemu "$(QEMU)" --kernel "$(LX_LINUX_KERNEL)" \
	    "$(LX_DIR)/performance" "$(LX_DIR)/benchmark/disk-exec/results/$(if $(filter %-uefi,$@),uefi,bios)-$(IOMMU_TEST_VENDOR)-exec-nic-linux-bench.serial"

# Run the same pinned workload as test-lx-linux, under a separate, disposable
# Tunix administrator policy. Never publish a production approval automatically.
.PHONY: test-lx-qualification test-lx-qualification-uefi
test-lx-qualification test-lx-qualification-uefi:
	$(MAKE) test-lx-linux
	$(MAKE) $(subst qualification,wheels,$@)
	$(PYTHON) -B tests/lx/evidence.py "$(LX_DIR)/lxqualify" \
	    "$(LX_TUNIX_BUILD)/disk-exec/results/$(if $(filter %-uefi,$@),uefi,bios)-$(IOMMU_TEST_VENDOR)-exec-nic-linux.wheels.json"

.PHONY: test-lx-python test-lx-python-uefi
test-lx-python test-lx-python-uefi:
	$(MAKE) $(subst python,tunix,$@) LX_PYTHON_TESTS=1

.PHONY: test-lx-wheels test-lx-wheels-uefi
test-lx-wheels test-lx-wheels-uefi:
	$(MAKE) $(subst wheels,tunix,$@) LX_WHEELS=1

ifeq ($(LX_WORKER_TEST),1)
$(BUILD_DIR)/kernel/tests/ext2.o: private CPPFLAGS += -DTUNIX_LX_WORKER_TEST=1
disk-exec-programs: $(addprefix $(BUILD_DIR)/userspace/,linux-static.elf linux-pie.elf linux-unmarked.elf linux-run.elf)
$(BUILD_DIR)/userspace/tests/disk_static.o $(BUILD_DIR)/userspace/init/main.o: private USER_EXTRA_CPPFLAGS += -DTUNIX_LX_WORKER_TEST=1
$(BUILD_DIR)/userspace/tests/disk_static.o: userspace/tests/linux_worker.hpp
ifeq ($(LX_BENCHMARK),1)
$(BUILD_DIR)/userspace/tests/disk_static.o: private USER_EXTRA_CPPFLAGS += -DTUNIX_LX_BENCHMARK=1
$(BUILD_DIR)/userspace/tests/disk_static.o: tests/lx/compare.hpp
endif

$(BUILD_DIR)/userspace/linux-static.elf: private LX_LINK := -static -no-pie
$(BUILD_DIR)/userspace/linux-pie.elf: private LX_LINK := -static-pie -fPIE
$(BUILD_DIR)/userspace/linux-static.elf $(BUILD_DIR)/userspace/linux-pie.elf: tests/lx/static.c mk/lx.mk
	@mkdir -p "$(@D)"
	$(HOST_CC) -O2 -Wall -Wextra -Werror $(LX_LINK) -fcf-protection=full -mshstk "$<" -o "$@"

$(BUILD_DIR)/userspace/linux-unmarked.elf: tests/lx/unmarked.c mk/lx.mk
	@mkdir -p "$(@D)"
	$(HOST_CC) -O2 -Wall -Wextra -Werror -nostdlib -static -no-pie -fcf-protection=none "$<" -o "$@"

LX_PAYLOAD := $(BUILD_DIR)/userspace/linux
disk-exec-programs: $(LX_PAYLOAD)/ipc $(LX_PAYLOAD)/dynamic $(LX_PAYLOAD)/test.so $(LX_PAYLOAD)/unmarked.so \
        $(LX_PAYLOAD)/ld.so $(LX_PAYLOAD)/libc.so.6 $(LX_PAYLOAD)/libm.so.6 \
        $(LX_PAYLOAD)/libgcc_s.so.1 $(LX_PAYLOAD)/libstdc++.so.6 $(LX_PAYLOAD)/libz.so.1 \
        $(LX_PAYLOAD)/echo $(LX_PAYLOAD)/cat $(LX_PAYLOAD)/runtime-branch

$(LX_PAYLOAD)/ipc: tests/lx/ipc.c mk/lx.mk
	@mkdir -p "$(@D)"
	$(HOST_CC) -O2 -Wall -Wextra -Werror -fcf-protection=full -mshstk -fPIE -pie "$<" -o "$@"
$(LX_PAYLOAD)/dynamic: tests/lx/dynamic.cpp mk/lx.mk
	@mkdir -p "$(@D)"
	$(HOST_CXX) $(LX_CXXFLAGS) -fcf-protection=full -mshstk -fPIE -pie -pthread "$<" -ldl -o "$@"
$(LX_PAYLOAD)/test.so: private LX_CET := full
$(LX_PAYLOAD)/unmarked.so: private LX_CET := none
$(LX_PAYLOAD)/test.so $(LX_PAYLOAD)/unmarked.so: tests/lx/plugin.cpp mk/lx.mk
	@mkdir -p "$(@D)"
	$(HOST_CXX) $(LX_CXXFLAGS) -fcf-protection=$(LX_CET) -fPIC -shared "$<" -o "$@"

$(LX_PAYLOAD)/echo: /usr/bin/echo
$(LX_PAYLOAD)/cat: /usr/bin/cat
$(LX_PAYLOAD)/runtime-branch: $(LX_BRANCH)
$(LX_PAYLOAD)/libc.so.6: $(LX_GLIBC)/libc.so
$(LX_PAYLOAD)/libm.so.6: $(LX_GLIBC)/math/libm.so
$(LX_PAYLOAD)/ld.so: $(LX_GLIBC)/elf/ld.so
$(LX_PAYLOAD)/libgcc_s.so.1: $(shell $(HOST_CXX) -print-file-name=libgcc_s.so.1)
$(LX_PAYLOAD)/libstdc++.so.6: $(shell $(HOST_CXX) -print-file-name=libstdc++.so.6)
$(LX_PAYLOAD)/libz.so.1: $(shell $(HOST_CXX) -print-file-name=libz.so.1)
$(addprefix $(LX_PAYLOAD)/,echo cat runtime-branch libc.so.6 libm.so.6 ld.so libgcc_s.so.1 libstdc++.so.6 libz.so.1):
	install -D -m 755 "$<" "$@"
endif

# Private GNU/Linux glibc. Specialize image mappings, spawn and the optional
# I/O hook. No host installation, compiler sysroot or native libc changes.
$(LX_DIR)/gnu/configured: tools/lx/glibc/prepare.sh tools/lx/glibc/dl-map-segments.h tools/lx/glibc/spawn.patch tools/lx/glibc/transport.patch include/tunix/linux_loader.h
	sh tools/lx/glibc/prepare.sh "$(abspath $(LX_DIR))"
	@touch "$@"

$(LX_DIR)/gnu/built: $(LX_DIR)/gnu/configured
	$(MAKE) -C "$(LX_DIR)/gnu/obj" all
	@touch "$@"

.PHONY: lx-glibc
lx-glibc: $(LX_DIR)/gnu/built

# Deliberately opt-in. Do not stage the experimental runtime in demo images.
.PHONY: linux-run
linux-run: $(BUILD_DIR)/userspace/linux-run.elf $(BUILD_DIR)/userspace/linux-run.1

$(BUILD_DIR)/userspace/linux-run.1: tools/lx/linux-run.1
	install -D -m 644 "$<" "$@"

$(BUILD_DIR)/userspace/linux-run.elf: $(BUILD_DIR)/userspace/tools/linux_run.o $(USER_COMMON) mk/lto.mk tools/lto_link.py
	+$(USER_LD) -z shstk -pie --no-dynamic-linker -z now -z relro --gc-sections -o "$@" $(filter %.o,$^)
-include $(BUILD_DIR)/userspace/tools/linux_run.d

.PHONY: lx-runtime
lx-runtime: lxqualify lx-glibc $(if $(filter 1,$(LX_DESKTOP)),$(addprefix $(LX_DIR)/,lx-window lx-qt lx-gtk))
	$(PYTHON) -B tools/lx/runtime.py --build "$(LX_DIR)" --qualifier "$(LX_DIR)/lxqualify" \
	    --obj "$(LX_DIR)/gnu/obj" --python "$(LX_PYTHON)" $(if $(filter 1,$(LX_WHEELS)),--wheels) $(if $(filter 1,$(LX_DESKTOP)),--desktop) $(if $(filter 1,$(LX_RENDER)),--render)

# Tunix-built Linux components use the guest baseline. Leave the upstream
# distribution binaries and the portable Linux reference probes alone.
LX_CLIENT_FLAGS := -O2 $(USER_ISA_FLAGS) -fcf-protection=full
LX_JOBS = $(or $(patsubst -j%,%,$(filter -j%,$(MAKEFLAGS))),1)
.PHONY: lx-check-flags
$(LX_DIR)/client.flags: lx-check-flags
	@mkdir -p "$(@D)"
	@printf '%s\n' '$(LX_CLIENT_FLAGS)' >"$@.tmp"
	@cmp -s "$@.tmp" "$@" && rm "$@.tmp" || mv "$@.tmp" "$@"

# GNU ABI modules. Keep host headers and the guest Tunix sysroot separate.
LX_MODULE_FLAGS := $(LX_CXXFLAGS) -fno-exceptions -fno-rtti -fcf-protection=full \
    -fPIC -shared -Wl,-z,now,-z,relro,-z,defs -Iinclude $(USER_ISA_FLAGS)
$(LX_DIR)/libnss_tunix.so.2: tools/lx/nss.cpp tools/lx/nss.map mk/lx.mk $(LX_DIR)/client.flags
	@mkdir -p "$(@D)"
	$(HOST_CC) $(LX_MODULE_FLAGS) -MMD -MF "$@.d" -Wl,-soname,$(@F),--version-script,tools/lx/nss.map "$<" -o "$@"
-include $(LX_DIR)/libnss_tunix.so.2.d
lx-runtime: $(LX_DIR)/libnss_tunix.so.2 $(LX_DIR)/libtunix-transport.so.1

# Use Linux headers and the GNU C ABI, including the checked-copy and
# service protocol implementations also compiled into native Tunix libc.
LX_ADAPTER := $(addprefix $(LX_DIR)/adapter/,linux/transport.o libc/socket_direct.o \
              libc/unix_direct.o libc/terminal_direct.o libc/checked_copy.o libc/wait_x86.o)
$(LX_DIR)/adapter/%.o: userspace/%.cpp mk/lx.mk $(LX_DIR)/client.flags
	@mkdir -p "$(@D)"
	$(HOST_CXX) $(filter-out -shared,$(LX_MODULE_FLAGS)) -ftls-model=initial-exec \
	    -DTUNIX_NETWORK_DIRECT_SPINS=$(NETWORK_DIRECT_SPINS) -MMD -MP -c "$<" -o "$@"
$(LX_DIR)/adapter/libc/wait_x86.o: userspace/libc/wait_x86.S mk/lx.mk
	@mkdir -p "$(@D)"
	$(HOST_CC) -fcf-protection=full -DTUNIX_LINUX_TRANSPORT -fPIC -c "$<" -o "$@"
$(LX_DIR)/libtunix-transport.so.1: $(LX_ADAPTER) userspace/linux/transport.map
	$(HOST_CC) -shared -Wl,-z,now,-z,relro,-z,defs,-soname,$(@F),--version-script,userspace/linux/transport.map $(LX_ADAPTER) -o "$@"
-include $(LX_ADAPTER:.o=.d)


# Selective rebuild example. The Linux compiler and Python headers match the
# Linux executable. Verify its SHSTK property without forcing a linker marker.
LX_PYTHON_INCLUDE ?= /usr/include/python3.13
LX_MARKUPSAFE := $(LX_DIR)/markupsafe/_speedups.cpython-313-x86_64-linux-gnu.so
$(LX_DIR)/markupsafe/_speedups.c: tools/lx/rebuild.py tools/lx/archives.py
	$(PYTHON) -B tools/lx/rebuild.py "$(@D)"

$(LX_MARKUPSAFE): $(LX_DIR)/markupsafe/_speedups.c mk/lx.mk $(LX_DIR)/client.flags
	$(HOST_CC) $(LX_CLIENT_FLAGS) -fPIC -shared \
	    -fvisibility=hidden -I"$(LX_PYTHON_INCLUDE)" -Wl,-z,now,-z,relro \
	    -MMD -MF "$@.d" "$<" -o "$@"
-include $(LX_MARKUPSAFE).d
lx-runtime: $(LX_MARKUPSAFE)

.PHONY: lx-packages
lx-packages: linux-run lx-runtime
	$(PYTHON) -B tools/lx/packages.py "$(LX_DIR)" $(if $(LX_EVIDENCE),--evidence "$(LX_EVIDENCE)")

LX_GUI_DIR := $(LX_DIR)/linux-gui
LX_GUI_INCLUDE := $(LX_GUI_DIR)/usr/include/x86_64-linux-gnu/qt6
LX_GUI_LIB := $(LX_GUI_DIR)/usr/lib/x86_64-linux-gnu
$(LX_GUI_DIR)/built: tools/lx/desktop.py tools/lx/archives.py tools/lx/qt6.txt ports/gdk-pixbuf/package.json $(LX_DIR)/client.flags
	@mkdir -p "$(LX_DIR)"
	$(PYTHON) -B tools/lx/desktop.py "$(LX_DIR)" "$(LX_JOBS)" $(LX_CLIENT_FLAGS)
	@touch "$@"

LX_GUI_FLAGS := $(LX_CLIENT_FLAGS) -Werror -Wall -Wextra -fPIE -pie
$(LX_DIR)/lx-gtk: tests/lx/gtk.c tests/lx/frame.h $(LX_GUI_DIR)/built mk/lx.mk
	$(HOST_CC) $(LX_GUI_FLAGS) "$<" -L$(LX_GUI_LIB) $$(pkg-config --cflags --libs gtk+-3.0) -o "$@"
$(LX_DIR)/lx-qt: tests/lx/qt.cpp tests/lx/frame.h $(LX_GUI_DIR)/built mk/lx.mk
	$(HOST_CXX) $(LX_GUI_FLAGS) -std=c++20 -I$(LX_GUI_INCLUDE) \
	    $(addprefix -I$(LX_GUI_INCLUDE)/,QtCore QtGui QtWidgets) "$<" \
	    -L$(LX_GUI_LIB) -Wl,-rpath-link,$(LX_GUI_LIB) -lQt6Widgets -lQt6Gui -lQt6Core -o "$@"

LX_XDG_SHELL ?= /usr/share/wayland-protocols/stable/xdg-shell/xdg-shell.xml
$(LX_DIR)/xdg-shell-client.h: $(LX_XDG_SHELL)
	@mkdir -p "$(@D)"
	wayland-scanner client-header "$<" "$@"
$(LX_DIR)/xdg-shell.c: $(LX_XDG_SHELL)
	@mkdir -p "$(@D)"
	wayland-scanner private-code "$<" "$@"
$(LX_DIR)/lx-window: tests/lx/wayland.c $(LX_DIR)/xdg-shell.c $(LX_DIR)/xdg-shell-client.h $(LX_DIR)/client.flags mk/lx.mk
	$(HOST_CC) $(LX_GUI_FLAGS) -I"$(LX_DIR)" $(filter %.c,$^) -lwayland-client -o "$@"

.PHONY: test-lx-desktop test-lx-desktop-uefi
test-lx-desktop test-lx-desktop-uefi:
	$(MAKE) $(subst desktop,packages,$@) LX_DESKTOP=1 LX_INSTALL_BUILD="$(LX_DIR)/desktop" \
	    USER_LTO=1 KERNEL_LTO=1

LX_INSTALL_BUILD ?= $(LX_DIR)/installed
.PHONY: test-lx-packages test-lx-packages-uefi lx-test-installed
$(BUILD_DIR)/userspace/lx-as-user.elf: $(BUILD_DIR)/userspace/tests/linux_as_user.o $(USER_COMMON) mk/lto.mk tools/lto_link.py
	+$(USER_LD) -z shstk -pie --no-dynamic-linker -z now -z relro --gc-sections -o "$@" $(filter %.o,$^)
-include $(BUILD_DIR)/userspace/tests/linux_as_user.d

# Exercise Linux symbol versions in the real package solver. These
# synthetic inputs are never included among the installable packages.
$(LX_DIR)/version-%/liblx-test.so.1: tests/lx/link.c mk/lx.mk
	@mkdir -p "$(@D)"
	printf 'LX_%s { global: answer; local: *; };\n' "$*" > "$@.map"
	$(HOST_CC) -O2 -fcf-protection=full -DPROVIDER=$* -shared -fPIC \
	    -Wl,-soname,$(@F),--version-script,$@.map -o "$@" "$<"

$(LX_DIR)/lx-link: tests/lx/link.c $(LX_DIR)/version-2/liblx-test.so.1 mk/lx.mk
	$(HOST_CC) $(LX_GUI_FLAGS) "$<" $(filter %.so.1,$^) -o "$@"

test-lx-packages test-lx-packages-uefi: lx-packages $(BUILD_DIR)/userspace/lx-as-user.elf \
        $(LX_DIR)/version-1/liblx-test.so.1 $(LX_DIR)/lx-link
	$(MAKE) lx-test-installed BUILD_DIR="$(LX_INSTALL_BUILD)" \
	    LX_PACKAGE_DIR="$(abspath $(LX_DIR)/packages)" LX_INSTALL_UEFI=$(if $(filter %-uefi,$@),1,0)

lx-test-installed: sdk
	+$(PYTHON) tools/ports.py stage $(TPKG_SELECTION_FLAGS) --port tpkg $(if $(filter 1,$(LX_DESKTOP)),--port tunix-compositor --port dbus) --build-dir "$(BUILD_DIR)" --sdk "$(SDK_DIR)"
	+$(SDK_GUEST) --linux-packages "$(LX_PACKAGE_DIR)" --vendor "$(IOMMU_TEST_VENDOR)" \
	    $(if $(filter 1,$(LX_INSTALL_UEFI)),--uefi) $(if $(filter 1,$(LX_RENDER)),--linux-render)

# Embedded Linux ABI vDSO. This is user code even when building a freestanding
# kernel. A single shared page, no host libc, no executable data or relocations.
LX_VDSO := $(BUILD_DIR)/kernel/linux-vdso.so.1
$(LX_VDSO): userspace/linux/vdso.cpp userspace/linux/vdso.ld userspace/libc/read_clock.hpp \
             include/tunix/clock_page.hpp mk/lx.mk
	@mkdir -p "$(@D)"
	$(CXX) -std=c++20 -ffreestanding -fno-exceptions -fno-rtti -fno-stack-protector \
	    -fno-asynchronous-unwind-tables -fcf-protection=full -mgeneral-regs-only -mshstk \
	    -fPIC -nostdlib -Iinclude -Os -Wall -Wextra -Werror -c "$<" -o "$@.o"
	$(LD) -shared -Bsymbolic -s -z defs --hash-style=both -soname linux-vdso.so.1 \
	    -T userspace/linux/vdso.ld "$@.o" -o "$@"
	@test "$$(wc -c < "$@")" -le 4096

$(BUILD_DIR)/kernel/arch/x86_64/linux_vdso.o: $(LX_VDSO)
$(BUILD_DIR)/kernel/arch/x86_64/linux_vdso.o: private CPPFLAGS += -DTUNIX_LINUX_VDSO='"$(abspath $(LX_VDSO))"'

LX_GL_DIR := $(LX_DIR)/linux-render
$(LX_GL_DIR)/built: tools/lx/render.py tools/lx/archives.py userspace/linux/render.c userspace/libc/render_client.c \
             ports/wayland/package.json ports/mesa/package.json $(wildcard ports/mesa/patches/*) \
             ports/tunix-wayland-protocols/data/tunix-buffer-v1.xml userspace/include/tunix/ipc.h \
             include/tunix/abi.h include/tunix/display_surface.h include/tunix/virgl.h \
             $(wildcard include/tunix/render*.h) include/tunix/linux_loader.h $(LX_DIR)/client.flags
	$(PYTHON) -B tools/lx/render.py "$(LX_DIR)" "$(LX_JOBS)" $(LX_CLIENT_FLAGS)
	@touch "$@"

$(LX_DIR)/lx-egl: tests/lx/egl.c tests/mesa/desktop.c tests/mesa/draw.h \
        tests/mesa/features.h tests/mesa/profile.h $(LX_GL_DIR)/built mk/lx.mk
	$(HOST_CC) $(LX_GUI_FLAGS) -DLX_RENDER -I"$(LX_GL_DIR)/include" $(filter %.c,$^) \
	    -L"$(LX_GL_DIR)/lib" -Wl,-rpath-link,"$(LX_GL_DIR)/lib" -lEGL -lGLESv2 -lOpenGL -ldl -o "$@"
$(LX_DIR)/lx-window-egl: tests/lx/wayland.c $(LX_DIR)/xdg-shell.c $(LX_DIR)/xdg-shell-client.h $(LX_GL_DIR)/built mk/lx.mk
	$(HOST_CC) $(LX_GUI_FLAGS) -DLX_WINDOW_EGL -I"$(LX_DIR)" -I"$(LX_GL_DIR)/include" \
	    $(filter %.c,$^) -L"$(LX_GL_DIR)/lib" -Wl,-rpath-link,"$(LX_GL_DIR)/lib" \
	    -lwayland-client -lwayland-egl -lEGL -lGLESv2 -o "$@"
lx-runtime: $(if $(filter 1,$(LX_RENDER)),$(LX_DIR)/lx-egl $(LX_DIR)/lx-window-egl)

.PHONY: test-lx-render
test-lx-render:
	$(MAKE) test-lx-packages-uefi LX_DESKTOP=1 LX_RENDER=1 LX_INSTALL_BUILD="$(LX_DIR)/desktop" \
	    USER_LTO=1 KERNEL_LTO=1
