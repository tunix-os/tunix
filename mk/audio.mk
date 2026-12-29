# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

AUDIO_TEST ?= 0
AUDIO_CLIENT := $(BUILD_DIR)/userspace/audio/client.o
AUDIO_ENGINE := $(addprefix $(BUILD_DIR)/userspace/services/audio/,main.o engine.o pcm.o)
AUDIO_TOOLS := $(BUILD_DIR)/userspace/tools/audioctl.o $(BUILD_DIR)/userspace/tools/audio_wave.o
ifeq ($(AUDIO_TEST),1)
AUDIO_TOOLS += $(BUILD_DIR)/userspace/tests/audio.o
endif
AUDIO_SDK := $(wildcard data/driver-sdk/include/tunix/driver/audio*.hpp)
AUDIO_INCLUDE := -Idata/driver-sdk/include
$(AUDIO_ENGINE) $(AUDIO_CLIENT) $(AUDIO_TOOLS): private USER_FLAGS += $(AUDIO_INCLUDE)
$(AUDIO_CLIENT): private USER_FLAGS += -fPIC -fno-lto
$(BUILD_DIR)/userspace/libtunix-audio.so.1: $(AUDIO_CLIENT)
	+$(USER_LD) -z shstk -shared --hash-style=sysv -z now -z relro -soname libtunix-audio.so.1 -o "$@" "$<"
$(BUILD_DIR)/userspace/libtunix-audio.a: $(AUDIO_CLIENT)
	$(USER_AR) rcs "$@" "$<"
$(BUILD_DIR)/userspace/audio-srv.elf: $(AUDIO_ENGINE) $(USER_COMMON)
	+$(USER_LD) -z shstk -pie --no-dynamic-linker -z now -z relro --gc-sections -o "$@" $(filter %.o,$^)
$(BUILD_DIR)/userspace/audioctl.elf: $(AUDIO_TOOLS) $(AUDIO_CLIENT) $(USER_COMMON)
	+$(USER_LD) -z shstk -pie --no-dynamic-linker -z now -z relro --gc-sections -o "$@" $(filter %.o,$^)
-include $(AUDIO_ENGINE:.o=.d) $(AUDIO_CLIENT:.o=.d) $(AUDIO_TOOLS:.o=.d)

.PHONY: test-audio benchmark-audio audio-library
test: test-audio
audio-library: $(addprefix $(BUILD_DIR)/userspace/,libtunix-audio.so.1 libtunix-audio.a)
test-audio: $(BUILD_DIR)/tests/audio
	"$<"
benchmark-audio: $(BUILD_DIR)/tests/audio-benchmark
	"$<"
AUDIO_HOST_DSP := $(addprefix userspace/services/audio/,pcm.cpp pcm.hpp pcm_vector.hpp) \
                  $(AUDIO_SDK) include/tunix/audio.h include/tunix/audio_protocol.h mk/audio.mk
$(BUILD_DIR)/tests/audio-benchmark: tests/audio_benchmark.cpp $(AUDIO_HOST_DSP)
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -march=native -Wall -Wextra -Werror -Iinclude $(AUDIO_INCLUDE) -Iuserspace/services/audio $(filter %.cpp,$^) -o "$@"
$(BUILD_DIR)/tests/audio: tests/audio.cpp tests/audio_usb.cpp tests/audio_hda.cpp \
    userspace/drivers/usb-audio/descriptor.hpp include/tunix/usb_audio.h \
    userspace/drivers/hda/codec.hpp userspace/drivers/hda/display.hpp include/tunix/hardware/hda.hpp \
    userspace/services/audio/timing.hpp $(AUDIO_HOST_DSP)
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -march=native -Wall -Wextra -Werror -pthread -Iinclude $(AUDIO_INCLUDE) -Iuserspace/services/audio $(filter %.cpp,$^) -o "$@"

AUDIO_FIXTURE ?= loopback
.PHONY: force-audio-profile
$(BUILD_DIR)/userspace/audio-profile: force-audio-profile
	@mkdir -p "$(@D)"
	@printf '%s\n' '$(AUDIO_TEST) $(AUDIO_FIXTURE)' > "$@.tmp"
	@cmp -s "$@.tmp" "$@" && unlink "$@.tmp" || mv -f "$@.tmp" "$@"
$(BUILD_DIR)/userspace/init/main.o $(BUILD_DIR)/userspace/tools/audioctl.o: $(BUILD_DIR)/userspace/audio-profile
$(AUDIO_TOOLS): private USER_EXTRA_CPPFLAGS += -DTUNIX_AUDIO_TEST=$(AUDIO_TEST)
$(BUILD_DIR)/userspace/init/main.o: private USER_EXTRA_CPPFLAGS += -DTUNIX_AUDIO_TEST=$(AUDIO_TEST) -DTUNIX_AUDIO_FIXTURE='"$(AUDIO_FIXTURE)"'

AUDIO_USB := $(BUILD_DIR)/userspace/drivers/usb-audio/main.o
$(AUDIO_USB): private USER_FLAGS += $(AUDIO_INCLUDE)
$(BUILD_DIR)/userspace/usb-audio-drv.elf: $(AUDIO_USB) $(USER_COMMON) $(DRIVER_CONTRACT_DIR)/usb-audio.o
	+$(USER_LD) -z shstk -pie --no-dynamic-linker -z now -z relro --gc-sections -o "$@" $(filter %.o,$^)
-include $(AUDIO_USB:.o=.d)

AUDIO_HDA := $(BUILD_DIR)/userspace/drivers/hda/main.o
$(AUDIO_HDA): private USER_FLAGS += $(AUDIO_INCLUDE)
$(BUILD_DIR)/userspace/hda-drv.elf: $(AUDIO_HDA) $(USER_COMMON) $(DRIVER_CONTRACT_DIR)/hda.o
	+$(USER_LD) -z shstk -pie --no-dynamic-linker -z now -z relro --gc-sections -o "$@" $(filter %.o,$^)
-include $(AUDIO_HDA:.o=.d)

AUDIO_VIRTIO := $(BUILD_DIR)/userspace/drivers/virtio-snd/main.o
$(AUDIO_VIRTIO): private USER_FLAGS += $(AUDIO_INCLUDE)
$(BUILD_DIR)/userspace/virtio-snd-drv.elf: $(AUDIO_VIRTIO) $(USER_COMMON) $(DRIVER_CONTRACT_DIR)/virtio-snd.o
	+$(USER_LD) -z shstk -pie --no-dynamic-linker -z now -z relro --gc-sections -o "$@" $(filter %.o,$^)
-include $(AUDIO_VIRTIO:.o=.d)

# Keep the deterministic duplex/null and rendered WAV tests separate.
AUDIO_SCENARIO ?= playback
AUDIO_CONTROLLER ?= virtio
AUDIO_CODEC ?= hda-duplex
AUDIO_CODEC_ADDRESS ?= 0
AUDIO_BACKEND = --controller "$(AUDIO_CONTROLLER)" --codec "$(AUDIO_CODEC)" --address "$(AUDIO_CODEC_ADDRESS)"
AUDIO_CASE = $(if $(filter loopback duplex stress recovery driver-loss routes unplug reopen,$(AUDIO_SCENARIO)),$(AUDIO_SCENARIO),hardware)
AUDIO_ROOT = $(BUILD_DIR)/audio-live
AUDIO_CHECK_UEFI = $(filter %-uefi,$@)
AUDIO_STREAMS ?= 2
.PHONY: test-audio-live test-audio-live-uefi
test-audio-live test-audio-live-uefi:
	$(MAKE) BUILD_DIR="$(AUDIO_ROOT)" AUDIO_TEST=1 AUDIO_FIXTURE="$(AUDIO_CASE)" \
	  SELF_TESTS=0 SCHED_DEBUG=0 BUSYBOX=0 BASH=0 IOMMU_BOOT=1 ACPI_NAMESPACE=1 \
	  ACPI_RUNTIME=1 ACPI_HARDWARE=1 USB_BOOT=$(if $(filter usb,$(AUDIO_CONTROLLER)),1,0) PCI_DISCOVERY=auto disk$(if $(AUDIO_CHECK_UEFI),-uefi)
	$(PYTHON) tools/audio_fixture.py $(AUDIO_BACKEND) --scenario "$(AUDIO_SCENARIO)" --qemu "$(QEMU)" \
	  --iommu "$(IOMMU_TEST_VENDOR)" --streams "$(AUDIO_STREAMS)" \
	  --disk "$(AUDIO_ROOT)/images/tunix$(if $(AUDIO_CHECK_UEFI),-uefi).img" \
	  --out "$(AUDIO_ROOT)/results/$(AUDIO_CONTROLLER)-$(AUDIO_SCENARIO)-$(IOMMU_TEST_VENDOR)$(if $(AUDIO_CHECK_UEFI),-uefi)" \
	  $(if $(AUDIO_CHECK_UEFI),--uefi --ovmf-code "$(OVMF_CODE)" --ovmf-vars "$(OVMF_VARS)")

# Compile against the exported SDK and the exact packages that populate the
# test image. Each invocation uses its own root, never the user's demo disk.
.PHONY: test-audio-apps test-audio-apps-uefi
AUDIO_GUEST := $(BUILD_DIR)/audio-apps
.PHONY: test-audio-compat test-audio-compat-uefi
AUDIO_COMPAT = $(filter test-audio-compat%,$@)
AUDIO_NATIVE_PACKAGES := libsdl2-dev libsdl2-mixer-dev libasound2-dev alsa-utils
AUDIO_COMPAT_PACKAGES := libpipewire-0.3-dev pipewire-pulse pipewire-jack-dev \
                         libpulse-dev pulseaudio-utils libsndfile1-dev
test-audio-apps test-audio-apps-uefi test-audio-compat test-audio-compat-uefi:
	+$(MAKE) BUILD_DIR="$(AUDIO_GUEST)" AUDIO_TEST=1 AUDIO_FIXTURE=applications \
	  ROOT_DISK=1 ROOT_TRANSPORT=ahci ROOT_BOOT_TEST=1 SELF_TESTS=0 SCHED_DEBUG=0 \
	  BUSYBOX=1 BASH=0 IOMMU_BOOT=1 ACPI_NAMESPACE=1 ACPI_RUNTIME=1 ACPI_HARDWARE=1 \
	  PCI_DISCOVERY=auto USB_BOOT=$(if $(filter usb,$(AUDIO_CONTROLLER)),1,0) LTO_DEFAULT=1 disk$(if $(AUDIO_CHECK_UEFI),-uefi) root-programs
	+$(MAKE) BUILD_DIR="$(AUDIO_GUEST)" LTO_DEFAULT=1 SELF_TESTS=0 SCHED_DEBUG=0 ports-stage \
	  PORTS="$(if $(AUDIO_COMPAT),$(AUDIO_COMPAT_PACKAGES),$(AUDIO_NATIVE_PACKAGES))"
	$(PYTHON) tools/audio_apps.py --build "$(AUDIO_GUEST)" --guest "$(AUDIO_GUEST)" \
	  $(if $(AUDIO_COMPAT),--compat $(if $(filter unplug,$(AUDIO_SCENARIO)),--unplug)) $(if $(filter duplex,$(AUDIO_SCENARIO)),--capture)
	$(PYTHON) tools/audio_fixture.py $(AUDIO_BACKEND) --streams "$(AUDIO_STREAMS)" --qemu "$(QEMU)" --scenario "$(AUDIO_SCENARIO)" \
	  --iommu "$(IOMMU_TEST_VENDOR)" --disk "$(AUDIO_GUEST)/images/tunix$(if $(AUDIO_CHECK_UEFI),-uefi).img" \
	  --root "$(AUDIO_GUEST)/audio.img" --copies $(if $(AUDIO_COMPAT),3,4) \
	  --out "$(AUDIO_GUEST)/results/$(if $(AUDIO_COMPAT),compat-,)$(AUDIO_CONTROLLER)-$(IOMMU_TEST_VENDOR)-$(AUDIO_SCENARIO)$(if $(AUDIO_CHECK_UEFI),-uefi)" \
	  $(if $(AUDIO_CHECK_UEFI),--uefi --ovmf-code "$(OVMF_CODE)" --ovmf-vars "$(OVMF_VARS)")

.PHONY: test-audio-desktop
AUDIO_DESKTOP := $(BUILD_DIR)/audio-desktop
test-audio-desktop:
	+$(MAKE) tvvt-native-images TVVT_NATIVE_DIR="$(AUDIO_DESKTOP)" \
	  TVVT_NATIVE_PANEL=quickshell TVVT_NATIVE_RENDERER=pixman TVVT_NATIVE_LOGIN=firstboot \
	  TVVT_NATIVE_EXTRA_PORTS="tunix-appearance alsa-utils pipewire-audio pulseaudio-utils" TVVT_NATIVE_ROOT_SIZE_MB=1536 LTO_DEFAULT=1
	$(PYTHON) tools/ahci_test.py --profile root --shell --shell-kind busybox --one-disk --login-fixture \
	  --wayland-login --tvvt-native pixman --tvvt-native-panel quickshell --tvvt-suite sound \
	  --uefi --vendor "$(IOMMU_TEST_VENDOR)" --memory-mib 8192 \
	  --root-source "$(AUDIO_DESKTOP)/root.img" --disk "$(AUDIO_DESKTOP)/images/tvvt-native.img" \
	  --executables "$(AUDIO_DESKTOP)/userspace" --output "$(AUDIO_DESKTOP)/$(IOMMU_TEST_VENDOR)-results"
