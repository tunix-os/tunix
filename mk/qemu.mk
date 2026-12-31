# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

# Shared across recursive builds and BUILD_DIR variants; never use the system QEMU.
override QEMU := $(abspath build/tools/qemu-build/qemu-system-x86_64)

.PHONY: qemu-build check-qemu
qemu-build:
	bash tools/build-qemu.sh

check-qemu:
	@test -x "$(QEMU)" || { echo 'Missing local QEMU 11: run make qemu-build first' >&2; exit 1; }
	@"$(QEMU)" --version | head -n 1 | grep -Fq 'version 11.1.2' || { echo 'Unexpected local QEMU version: run make qemu-build' >&2; exit 1; }

run qemu run-headless debug smoke: check-qemu

QEMU_MEMORY ?= 8192M

# Interactive launches expose host capabilities with hardware acceleration.
# CET execution needs KVM and QEMU 11 or newer. TCG is used for rejection tests.
QEMU_ACCEL ?= kvm
# Keep native-only features such as invariant TSC visible.
QEMU_CPU ?= host,migratable=off
QEMU_TEST_CPU ?= host,migratable=off
QEMU_TEST_ACCEL ?= kvm
QEMU_CPUS ?= 4
QEMU_FLAGS ?=
GDB_PORT ?= 1234

# Normal KVM launches require a native wait instruction. QEMU rejects a requested
# feature it cannot expose, and libc separately qualifies execution in ring 3.
export QEMU_WAIT ?= auto
QEMU_HOST_MWAITX := $(shell grep -m1 '^flags' /proc/cpuinfo 2>/dev/null | grep -qw mwaitx && printf yes)
QEMU_NATIVE_WAIT := $(if $(QEMU_HOST_MWAITX),mwaitx,waitpkg)
ifeq ($(QEMU_WAIT),auto)
QEMU_WAIT_PROFILE := $(QEMU_NATIVE_WAIT)
else
QEMU_WAIT_PROFILE := $(QEMU_WAIT)
endif
ifeq ($(QEMU_WAIT_PROFILE),mwaitx)
QEMU_WAIT_CPU := ,mwaitx=on,waitpkg=off,enforce=on
QEMU_WAIT_FLAGS := -overcommit cpu-pm=on
else ifeq ($(QEMU_WAIT_PROFILE),waitpkg)
QEMU_WAIT_CPU := ,mwaitx=off,waitpkg=on,enforce=on
QEMU_WAIT_FLAGS := -overcommit cpu-pm=off
else
$(error QEMU_WAIT must be auto, mwaitx, or waitpkg)
endif

# Normal virtual-platform handoff is explicit and independent of CPU passthrough.
QEMU_IOMMU ?= auto
QEMU_MACHINE ?= q35
QEMU_HOST_AMD := $(shell grep -m1 '^vendor_id' /proc/cpuinfo 2>/dev/null | grep -q AuthenticAMD && printf yes)
QEMU_IOMMU_PROFILE := $(if $(filter auto,$(QEMU_IOMMU)),$(if $(QEMU_HOST_AMD),amd,intel),$(QEMU_IOMMU))
ifeq ($(filter $(QEMU_IOMMU_PROFILE),amd intel none),)
$(error QEMU_IOMMU must be auto, amd, intel, or none)
endif
ifneq ($(QEMU_IOMMU_PROFILE),none)
ifneq ($(QEMU_MACHINE),q35)
$(error QEMU IOMMU activation requires QEMU_MACHINE=q35)
endif
# Keep comma-containing device options outside Make function argument parsing.
ifeq ($(QEMU_IOMMU_PROFILE),amd)
QEMU_IOMMU_FLAGS := -device amd-iommu,id=vi,dma-remap=on,intremap=on,xtsup=on,device-iotlb=off
else
QEMU_IOMMU_FLAGS := -device intel-iommu,id=vi,intremap=on,device-iotlb=off
endif
QEMU_IOMMU_FLAGS += -fw_cfg name=opt/tunix/iommu,string=q35-isolated-v1
QEMU_MACHINE_FLAGS := $(QEMU_MACHINE),kernel-irqchip=split
else
QEMU_MACHINE_FLAGS := $(QEMU_MACHINE)
endif

QEMU_GPU ?= $(if $(and $(filter demo,$(MAKECMDGOALS)),$(filter-out none,$(QEMU_IOMMU_PROFILE))),1,0)
# The desktop can run on a 2D GPU alone, but SuperTuxKart requires OpenGL.
QEMU_VIRGL ?= $(if $(and $(filter demo,$(MAKECMDGOALS)),$(filter 1,$(SUPERTUXKART))),1,0)
# A PCI address range, populated only for live persistent buffers. Use 0
# to qualify the plain VirGL transport without host-visible storage.
QEMU_GPU_HOSTMEM ?= 1G
# KVM can deliver virtqueue kicks without routing each write through QEMU's
# MMIO exit handler. Disable for transport comparisons, even with no blob BAR.
QEMU_GPU_IOEVENTFD ?= 1
export QEMU_GPU_HOSTMEM QEMU_GPU_IOEVENTFD
QEMU_GPU_MODEL := $(if $(filter 1,$(QEMU_VIRGL)),virtio-vga-gl,virtio-vga)
ifeq ($(QEMU_VIRGL),1)
QEMU_GPU_DISPLAY ?= gtk,zoom-to-fit=off,gl=on
else
QEMU_GPU_DISPLAY ?= gtk,zoom-to-fit=off
endif
ifeq ($(QEMU_GPU),1)
QEMU_GPU_WIDTH ?= 1920
QEMU_GPU_HEIGHT ?= 1080
QEMU_GPU_FLAGS := -vga none -device pcie-root-port,id=gpurp,bus=pcie.0,addr=2,chassis=1,hotplug=off
# The JSON outputs array gives each virtual connector its own mode. Keep the
# single-viewer GTK resize path unchanged unless the caller supplies a list.
ifneq ($(strip $(QEMU_GPU_OUTPUTS)),)
QEMU_GPU_LAYOUT := --gpu-outputs "$(QEMU_GPU_MODEL)" "$(QEMU_GPU_OUTPUTS)"
else
QEMU_GPU_LAYOUT := --single-output --gpu-outputs "$(QEMU_GPU_MODEL)" "$(QEMU_GPU_WIDTH)x$(QEMU_GPU_HEIGHT)"
endif
endif

# One reviewed NIC; the wrapper enables and reads back port ACS before boot.
# Demo defaults to NAT; ordinary run targets retain the isolated backend.
# Pass the selected value explicitly through demo's recursive make.
QEMU_NETWORK ?= $(if $(filter demo,$(MAKECMDGOALS)),user,isolated)
ifeq ($(QEMU_NETWORK),isolated)
QEMU_NETDEV := hubport,id=wire,hubid=0
else ifeq ($(QEMU_NETWORK),user)
QEMU_NETDEV := user,id=wire,net=10.0.2.0/24,dhcpstart=10.0.2.15
ifneq ($(strip $(QEMU_SSH_PORT)),)
QEMU_NETDEV := $(QEMU_NETDEV),hostfwd=tcp:127.0.0.1:$(QEMU_SSH_PORT)-:22
endif
else
$(error QEMU_NETWORK must be isolated or user)
endif
QEMU_NIC ?= $(if $(or $(filter none,$(QEMU_IOMMU_PROFILE)),$(filter usb,$(ROOT_TRANSPORT))),0,1)
ifeq ($(QEMU_NIC),1)
ifeq ($(QEMU_IOMMU_PROFILE),none)
$(error QEMU_NIC=1 requires a protected IOMMU profile)
endif
QEMU_NIC_FLAGS := -device pcie-root-port,id=rp2,bus=pcie.0,addr=3,chassis=2,hotplug=off -device e1000e,id=nic0,bus=rp2,addr=0,romfile=,mac=52:54:00:12:34:56,netdev=wire -netdev $(QEMU_NETDEV)
QEMU_RUN_OPTIONS := --nic --report "$(BUILD_DIR)/normal-nic-acs.json"
else ifneq ($(QEMU_NIC),0)
$(error QEMU_NIC must be 0 or 1)
endif

QEMU_AUDIO ?= $(if $(and $(filter demo,$(MAKECMDGOALS)),$(filter-out none,$(QEMU_IOMMU_PROFILE))),auto,off)
QEMU_MICROPHONE ?= 0
ifneq ($(QEMU_AUDIO),off)
ifeq ($(QEMU_IOMMU_PROFILE),none)
$(error QEMU_AUDIO requires a protected IOMMU profile)
endif
QEMU_RUN_OPTIONS += --audio "$(QEMU_AUDIO)" $(if $(filter 1,$(QEMU_MICROPHONE)),--microphone)
endif

ROOT_IMAGE ?= $(abspath build/data/root.img)
ifeq ($(ROOT_DISK),1)
ifeq ($(QEMU_IOMMU_PROFILE),none)
$(error ROOT_DISK requires a protected Q35 IOMMU profile)
endif
ifeq ($(ROOT_TRANSPORT),nvme)
QEMU_STORAGE_FLAGS := -device pcie-root-port,id=storageport,bus=pcie.0,addr=5,chassis=5,hotplug=off -device nvme,id=storage,bus=storageport,addr=0,serial=TUNIXROOT,max_ioqpairs=4,msix_qsize=5 -drive file=$(ROOT_IMAGE),format=raw,if=none,id=rootdata -device nvme-ns,bus=storage,shared=off,drive=rootdata,nsid=$(ROOT_UNIT)
else ifeq ($(ROOT_TRANSPORT),usb)
QEMU_STORAGE_FLAGS := -drive file=$(ROOT_IMAGE),format=raw,if=none,id=rootdata -device usb-storage,id=rootusb,bus=usb.0,drive=rootdata
else
QEMU_STORAGE_FLAGS := -device pcie-root-port,id=storageport,bus=pcie.0,addr=5,chassis=5,hotplug=off -device ich9-ahci,id=storage,bus=storageport,addr=0 -drive file=$(ROOT_IMAGE),format=raw,if=none,id=rootdata -device ide-hd,drive=rootdata,bus=storage.0
endif
QEMU_RUN_OPTIONS += --storage "$(ROOT_IMAGE)" $(if $(filter usb,$(ROOT_TRANSPORT)),--usb-storage)
run qemu run-headless debug run-uefi run-uefi-headless debug-uefi: root-image
endif
ROOT_IMAGE_ACTION ?= create
ROOT_LOGIN_POLICY ?= firstboot
ROOT_NETWORK_DHCP ?= 0
ROOT_NETWORK_PROFILE = $(if $(and $(filter user,$(QEMU_NETWORK)),$(filter 1,$(QEMU_NIC))),$(if $(filter 1,$(ROOT_NETWORK_DHCP)),user-dhcp,user),isolated)
ROOT_DEMO_SSH ?= 0
ROOT_SSH_OPTION = $(if $(filter 1,$(ROOT_DEMO_SSH)),--demo-sshd)
ROOT_TVVT_OPTIONS = $(if $(ROOT_TVVT_PANEL),--tvvt-panel "$(ROOT_TVVT_PANEL)") $(if $(filter 1,$(ROOT_TVVT_GPU)),--tvvt-gpu)
ROOT_TVVT_OPTIONS += $(if $(ROOT_TVVT_CONFIG),--tvvt-config "$(ROOT_TVVT_CONFIG)")
ROOT_SIZE_MB ?= 16384
ROOT_FS ?= ext4
EXT4_ROOT_DEFAULTS := rw,noatime,data=writeback
ROOT_OPTIONS ?= $(if $(filter ext4,$(ROOT_FS)),$(EXT4_ROOT_DEFAULTS),rw)
ROOT_SYSTEM_PACKAGES ?=
ROOT_SYSTEM_EXPORT = $(if $(strip $(ROOT_SYSTEM_PACKAGES)),--system-packages "$(ROOT_SYSTEM_PACKAGES)")
.PHONY: root-image root-reset root-check root-repair
root-image: root-programs
	$(PYTHON) tools/root_image.py $(ROOT_IMAGE_ACTION) --image "$(ROOT_IMAGE)" --programs "$(BUILD_DIR)/userspace" --size-mb "$(ROOT_SIZE_MB)" --filesystem "$(ROOT_FS)" --root-options "$(ROOT_OPTIONS)" --login "$(ROOT_LOGIN_POLICY)" --network "$(ROOT_NETWORK_PROFILE)" $(ROOT_SSH_OPTION) $(ROOT_TVVT_OPTIONS) --shell "$(INIT_SHELL)" $(if $(filter 1,$(BASH)),--include-bash) $(if $(strip $(PORTS) $(TPKG_LOCK)),--packages "$(BUILD_DIR)/ports-root") $(ROOT_SYSTEM_EXPORT)
root-reset: root-programs
	$(PYTHON) tools/root_image.py reset --image "$(ROOT_IMAGE)" --programs "$(BUILD_DIR)/userspace" --size-mb "$(ROOT_SIZE_MB)" --filesystem "$(ROOT_FS)" --root-options "$(ROOT_OPTIONS)" --login "$(ROOT_LOGIN_POLICY)" --network "$(ROOT_NETWORK_PROFILE)" $(ROOT_SSH_OPTION) $(ROOT_TVVT_OPTIONS) --shell "$(INIT_SHELL)" $(if $(filter 1,$(BASH)),--include-bash) $(if $(strip $(PORTS) $(TPKG_LOCK)),--packages "$(BUILD_DIR)/ports-root") $(ROOT_SYSTEM_EXPORT)
root-check root-repair:
	$(PYTHON) tools/root_image.py $(if $(filter root-repair,$@),repair,check) --image "$(ROOT_IMAGE)"

ifeq ($(USB_BOOT),1)
QEMU_USB_MOUSE ?= 1
QEMU_USB_FLAGS := -device pcie-root-port,id=usbrp,bus=pcie.0,addr=6,chassis=6,hotplug=off \
  -device qemu-xhci,id=usb,bus=usbrp,addr=0,msi=on,msix=off
QEMU_RUN_OPTIONS += --usb
ifeq ($(QEMU_USB_MOUSE),1)
QEMU_USB_FLAGS += -device $(or $(QEMU_USB_POINTER),usb-mouse),bus=usb.0
endif
endif
QEMU_COMMON := -machine $(QEMU_MACHINE_FLAGS) $(QEMU_IOMMU_FLAGS) $(QEMU_NIC_FLAGS) $(QEMU_USB_FLAGS) $(QEMU_STORAGE_FLAGS) -accel $(QEMU_ACCEL) -m $(QEMU_MEMORY) -cpu $(QEMU_CPU)$(QEMU_WAIT_CPU) $(QEMU_WAIT_FLAGS) -smp $(QEMU_CPUS) -no-reboot -no-shutdown -nic none
QEMU_DISK := -drive file=$(DISK_IMAGE),format=raw,if=ide,index=0 -boot c

.PHONY: run qemu run-headless debug smoke
run qemu: disk
	$(PYTHON) tools/run_qemu.py $(QEMU_RUN_OPTIONS) $(if $(filter debug,$@),--hold) -- "$(QEMU)" $(QEMU_COMMON) $(QEMU_DISK) -serial mon:stdio $(QEMU_FLAGS)

run-headless: disk
	$(PYTHON) tools/run_qemu.py $(QEMU_RUN_OPTIONS) $(if $(filter debug,$@),--hold) -- "$(QEMU)" $(QEMU_COMMON) $(QEMU_DISK) -display none -serial mon:stdio $(QEMU_FLAGS)

debug: disk
	$(PYTHON) tools/run_qemu.py $(QEMU_RUN_OPTIONS) $(if $(filter debug,$@),--hold) -- "$(QEMU)" $(QEMU_COMMON) $(QEMU_DISK) -display none -serial mon:stdio \
	  -S -gdb tcp:127.0.0.1:$(GDB_PORT) $(QEMU_FLAGS)

smoke: disk
	$(PYTHON) tools/smoke.py --qemu "$(QEMU)" --disk "$(DISK_IMAGE)" \
	  --machine "$(QEMU_MACHINE_FLAGS)" --iommu "$(QEMU_IOMMU_PROFILE)" --native-wait \
	  --accel "$(QEMU_TEST_ACCEL)" --memory "$(QEMU_MEMORY)" --cpu "$(QEMU_TEST_CPU)" --cpus "$(QEMU_CPUS)" --timeout 180 --expect '$(if $(filter 1,$(BASH) $(BUSYBOX)),tunix$$ ,keytest: ready>)'

OVMF_CODE ?= /usr/share/OVMF/OVMF_CODE_4M.fd
OVMF_VARS ?= /usr/share/OVMF/OVMF_VARS_4M.fd
.PHONY: run-uefi run-uefi-headless debug-uefi
run-uefi run-uefi-headless debug-uefi: check-qemu disk-uefi

run-uefi run-uefi-headless debug-uefi:
	$(PYTHON) tools/run_qemu.py --uefi $(if $(filter 1,$(QEMU_GPU)),--gpu $(QEMU_GPU_LAYOUT)) $(QEMU_RUN_OPTIONS) $(if $(filter debug-uefi,$@),--hold) --ovmf-code "$(OVMF_CODE)" --ovmf-vars "$(OVMF_VARS)" -- \
	  "$(QEMU)" $(QEMU_COMMON) $(QEMU_GPU_FLAGS) -drive file=$(UEFI_IMAGE),format=raw,if=ide,index=0 -boot c \
	  -serial mon:stdio $(if $(filter run-uefi-headless debug-uefi,$@),-display $(if $(and $(filter 1,$(QEMU_GPU)),$(filter 1,$(QEMU_VIRGL))),egl-headless,none),$(if $(filter 1,$(QEMU_GPU)),-display $(QEMU_GPU_DISPLAY))) \
	  $(if $(filter debug-uefi,$@),-S -gdb tcp:127.0.0.1:$(GDB_PORT)) $(QEMU_FLAGS)

.PHONY: smoke-uefi test-uefi
smoke-uefi test-uefi: check-qemu disk-uefi
	$(PYTHON) tools/smoke.py --disk "$(UEFI_IMAGE)" --uefi \
	  --ovmf-code "$(OVMF_CODE)" --ovmf-vars "$(OVMF_VARS)" \
	  --machine "$(QEMU_MACHINE_FLAGS)" --iommu "$(QEMU_IOMMU_PROFILE)" --native-wait \
	  --accel "$(QEMU_TEST_ACCEL)" --cpu "$(QEMU_TEST_CPU)" --cpus "$(QEMU_CPUS)" \
	  --memory "$(QEMU_MEMORY)" --timeout 180 --expect '$(if $(filter 1,$(BASH) $(BUSYBOX)),tunix$$ ,keytest: ready>)' \
	  --require 'firmware=UEFI display=RGB'

.PHONY: test-keyboard-uefi
test-keyboard-uefi: check-qemu disk-uefi
	$(PYTHON) tools/keyboard_test.py --disk "$(UEFI_IMAGE)" --uefi \
	  --ovmf-code "$(OVMF_CODE)" --ovmf-vars "$(OVMF_VARS)" \
	  --machine "$(QEMU_MACHINE_FLAGS)" --iommu "$(QEMU_IOMMU_PROFILE)" \
	  --cpu "$(QEMU_TEST_CPU)" --cpus "$(QEMU_CPUS)" --memory "$(QEMU_MEMORY)" --timeout 180 \
	  $(if $(filter mwaitx,$(QEMU_WAIT_PROFILE)),--cpu-pm) \
	  $(if $(filter 1,$(BASH)),--bash) $(if $(filter 1,$(BUSYBOX)),--busybox)

# User-facing production example. Rebuild its root from current recovery contents
# on every launch; ordinary root-image/run still preserve their existing disk.
DEMO_BUILD_DIR ?= $(BUILD_DIR)/demo
DEMO_LOGIN_POLICY ?= demo-graphical
DEMO_PANEL ?= quickshell
DEMO_DHCP ?= 1
# Provision the guest daemon independently of host forwarding.
DEMO_SSH ?= 1
DEMO_SSH_PORT ?= 2222
# The USB tablet spans the guest desktop. GTK reports absolute coordinates
# in just one viewer, with no monitor identity in the HID report. Use relative
# motion across heads and keep ungrabbed tablet motion for a single viewer.
qemu_comma := ,
demo: QEMU_USB_POINTER ?= $(if $(word 2,$(subst $(qemu_comma), ,$(QEMU_GPU_OUTPUTS))),usb-mouse,usb-tablet)
# Honor an explicit USB_BOOT override for launch and diagnostic comparisons.
DEMO_USB_BOOT ?= $(if $(filter-out file undefined,$(origin USB_BOOT)),$(USB_BOOT),$(if $(filter none,$(QEMU_IOMMU_PROFILE)),0,1))
DEMO_ROOT_IMAGE ?= $(abspath $(DEMO_BUILD_DIR)/data/root.img)
DEMO_BUILD_OPTIONS = LTO_DEFAULT=1 ROOT_DISK=1 ROOT_BOOT_TEST=0 BUSYBOX=1 BASH=0 ROOT_TRANSPORT="$(ROOT_TRANSPORT)" AHCI_BOOT=$(if $(filter ahci,$(ROOT_TRANSPORT)),1,0) NVME_BOOT=$(if $(filter nvme,$(ROOT_TRANSPORT)),1,0) USB_BOOT=$(if $(filter usb,$(ROOT_TRANSPORT)),1,$(DEMO_USB_BOOT)) AHCI_TEST=0 NVME_TEST=0 NVME_READ_TEST=0 \
	  SELF_TESTS=0 SCHED_DEBUG=0 PERF_TESTS=0 SERVICE_DEMO=0 \
	  SERVICE_BENCHMARK=0 IPC_BENCHMARK=0 SCHED_BENCHMARK=0 TASK_SCALE_COUNT=0 \
	  IOMMU_BOOT=1 ACPI_NAMESPACE=1 ACPI_RUNTIME=1 ACPI_HARDWARE=1 PCI_DISCOVERY=auto
.PHONY: demo
demo:
	$(MAKE) run-uefi BUILD_DIR="$(DEMO_BUILD_DIR)" ROOT_IMAGE="$(DEMO_ROOT_IMAGE)" \
	  QEMU_USB_POINTER="$(QEMU_USB_POINTER)" QEMU_AUDIO="$(QEMU_AUDIO)" \
	  PORTS="$(PORTS)" TPKG_LOCK="$(TPKG_LOCK)" GNU_PRODUCTS="$(or $(GNU_PRODUCTS),$(GNU_CROSS_DIR)/products)" \
	  QEMU_GPU="$(QEMU_GPU)" QEMU_VIRGL="$(QEMU_VIRGL)" QEMU_NETWORK="$(QEMU_NETWORK)" ROOT_NETWORK_DHCP="$(DEMO_DHCP)" \
	  QEMU_SSH_PORT="$(if $(filter 1,$(DEMO_SSH)),$(DEMO_SSH_PORT))" ROOT_DEMO_SSH="$(DEMO_SSH)" \
	  ROOT_TVVT_PANEL="$(DEMO_PANEL)" ROOT_TVVT_GPU="$(QEMU_VIRGL)" \
	  ROOT_IMAGE_ACTION=reset ROOT_LOGIN_POLICY="$(DEMO_LOGIN_POLICY)" $(DEMO_BUILD_OPTIONS)

LIVE_USB_BUILD_DIR ?= $(BUILD_DIR)/live-usb
LIVE_USB_IMAGE ?= $(LIVE_USB_BUILD_DIR)/images/tunix-live-usb.img
LIVE_USB_LOGIN ?= demo
.PHONY: live-usb live-usb-components test-live-usb
live-usb:
	+$(MAKE) live-usb-components BUILD_DIR="$(LIVE_USB_BUILD_DIR)" \
	  PORTS="$(PORTS)" TPKG_LOCK="$(TPKG_LOCK)" GNU_PRODUCTS="$(or $(GNU_PRODUCTS),$(GNU_CROSS_DIR)/products)" \
	  $(filter-out ROOT_TRANSPORT=% AHCI_BOOT=% NVME_BOOT=% USB_BOOT=%,$(DEMO_BUILD_OPTIONS)) \
	  ROOT_TRANSPORT=usb ROOT_PARTITION=2 USB_BOOT=1 AHCI_BOOT=0 NVME_BOOT=0 \
	  HARDWARE_SURVEY=0 DIAGNOSTIC_BOOT=0 N100_HANDOFF=0 N100_NIC=0
	$(PYTHON) tools/make_live_usb.py --kernel "$(LIVE_USB_BUILD_DIR)/kernel/tunix.elf" \
	  --programs "$(LIVE_USB_BUILD_DIR)/userspace" $(if $(strip $(PORTS) $(TPKG_LOCK)),--packages "$(LIVE_USB_BUILD_DIR)/ports-root") \
	  --filesystem "$(ROOT_FS)" --root-options "$(ROOT_OPTIONS)" \
	  --output "$(LIVE_USB_IMAGE)" --size-mb "$(ROOT_SIZE_MB)" --login "$(LIVE_USB_LOGIN)" \
	  --grub-dir "$(GRUB_EFI_DIR)" --gfxpayload "$(UEFI_GFXPAYLOAD)"

live-usb-components: kernel root-programs check-gpr
	+$(if $(strip $(PORTS) $(TPKG_LOCK)),$(MAKE) ports-stage)

test-live-usb: check-qemu
	$(PYTHON) tools/live_usb_test.py --uefi --ovmf-code "$(OVMF_CODE)" --ovmf-vars "$(OVMF_VARS)" \
	  --qemu "$(QEMU)" --image "$(LIVE_USB_IMAGE)" --output "$(LIVE_USB_BUILD_DIR)/test-$(IOMMU_TEST_VENDOR)" \
	  --vendor "$(IOMMU_TEST_VENDOR)"

# Match demo's image selection, rather than the separate ROOT_IMAGE default.
.PHONY: demo-check demo-repair
demo-check demo-repair:
	$(MAKE) $(if $(filter demo-repair,$@),root-repair,root-check) \
	  BUILD_DIR="$(DEMO_BUILD_DIR)" ROOT_IMAGE="$(DEMO_ROOT_IMAGE)"

# Explicit offline update preserves user files and refreshes only managed tools.
.PHONY: root-update-tools demo-update-tools
root-update-tools: root-programs
	$(PYTHON) tools/root_image.py update-tools --image "$(ROOT_IMAGE)" --programs "$(BUILD_DIR)/userspace"
demo-update-tools:
	$(MAKE) root-update-tools BUILD_DIR="$(DEMO_BUILD_DIR)" ROOT_IMAGE="$(DEMO_ROOT_IMAGE)" ROOT_DISK=1 BUSYBOX=1 BASH=0 SELF_TESTS=0 SCHED_DEBUG=0
