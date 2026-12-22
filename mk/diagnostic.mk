# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

# Build only: deployment and one-time GRUB selection are separate operations.
# Keep these objects away from normal/demo builds and persistent disk images.
DIAGNOSTIC_BUILD_DIR ?= $(BUILD_DIR)/diagnostic
DIAGNOSTIC_PROFILE := DIAGNOSTIC_BOOT=1 \
  $(foreach option,$(DIAGNOSTIC_DISABLED_OPTIONS),$(option)=0) TASK_SCALE_COUNT=0 \
  ACPI_NAMESPACE=1 ACPI_RUNTIME=1 ACPI_HARDWARE=1 PCI_DISCOVERY=auto IOMMU_BOOT=1 \
  LOG_LEVEL=3

.PHONY: diagnostic-uefi test-diagnostic-uefi
diagnostic-uefi:
	$(MAKE) disk-uefi BUILD_DIR="$(DIAGNOSTIC_BUILD_DIR)" $(DIAGNOSTIC_PROFILE) \
	  UEFI_LOADER="$(DIAGNOSTIC_BUILD_DIR)/images/tunix-diagnostic.efi"

# Leave normal IOMMU admission enabled without a virtual-platform handoff
# assertion. HPET-off also covers the ACPI-PM reference.
test-diagnostic-uefi: diagnostic-uefi check-qemu
	$(PYTHON) tools/smoke.py --disk "$(DIAGNOSTIC_BUILD_DIR)/images/tunix-uefi.img" \
	  --uefi --ovmf-code "$(OVMF_CODE)" --ovmf-vars "$(OVMF_VARS)" \
	  --qemu "$(QEMU)" --accel kvm --cpu "$(QEMU_CPU)$(QEMU_WAIT_CPU)" \
	  $(if $(filter mwaitx,$(QEMU_WAIT_PROFILE)),--cpu-pm) \
	  --machine q35,hpet=off --memory 5G --cpus 2 --timeout 120 \
	  --expect 'diagnostic: preflight workload complete; remaining online' \
	  --require 'firmware=UEFI display=RGB' \
	  --require 'diagnostic: embedded root and console ready' \
	  --require 'diagnostic: monotonic clock and timer sleep ready'

.PHONY: test-diagnostic-log
test: test-diagnostic-log
test-diagnostic-log: $(BUILD_DIR)/tests/diagnostic_log_test
	$<
$(BUILD_DIR)/tests/diagnostic_log_test: tests/diagnostic_log_test.cpp tests/hardware_heap.cpp kernel/diagnostic.cpp \
  kernel/include/kernel/diagnostic_log.hpp kernel/include/kernel/diagnostic.hpp kernel/include/kernel/log_ring.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -Iinclude -Ikernel/include \
	  -DTUNIX_DIAGNOSTIC_BOOT=1 -DTUNIX_DIAGNOSTIC_BUILD='"host-test"' \
	  -fsanitize=address,undefined -fno-sanitize-recover=all \
	  tests/diagnostic_log_test.cpp tests/hardware_heap.cpp kernel/diagnostic.cpp -pthread -o "$@"

.PHONY: test-diagnostic-screen test-diagnostic-fatal-screen test-diagnostic-overview
test-diagnostic-screen test-diagnostic-fatal-screen test-diagnostic-overview: diagnostic-uefi check-qemu
	$(PYTHON) tools/diagnostic_screen_test.py --qemu "$(QEMU)" \
	  --disk "$(DIAGNOSTIC_BUILD_DIR)/images/tunix-uefi.img" \
	  --output "$(DIAGNOSTIC_BUILD_DIR)/screen-results" --uefi \
	  --ovmf-code "$(OVMF_CODE)" --ovmf-vars "$(OVMF_VARS)" \
	  --cpu "$(QEMU_CPU)$(QEMU_WAIT_CPU)" \
	  $(if $(filter mwaitx,$(QEMU_WAIT_PROFILE)),--cpu-pm) \
	  $(if $(filter test-diagnostic-fatal-screen,$@),--inject-nmi) \
	  $(if $(filter test-diagnostic-overview,$@),--expect 'HARDWARE OVERVIEW cycle 2' --timeout 300)

# Explicit native USB shell qualification. No storage or general device grants;
# the exact N100 board handoff and restricted firmware display remain mandatory.
USB_HARDWARE_BUILD_DIR ?= $(BUILD_DIR)/usb-hardware
.PHONY: usb-hardware-uefi
usb-hardware-uefi:
	$(MAKE) disk-uefi check-gpr BUILD_DIR="$(USB_HARDWARE_BUILD_DIR)" \
	  $(foreach option,$(DIAGNOSTIC_DISABLED_OPTIONS),$(option)=0) \
	  DIAGNOSTIC_BOOT=0 N100_HANDOFF=1 USB_BOOT=1 USB_START_TEST=0 USB_RUNTIME_TEST=0 \
	  BUSYBOX=1 BASH=0 TASK_SCALE_COUNT=0 ACPI_NAMESPACE=1 ACPI_RUNTIME=1 ACPI_HARDWARE=1 \
	  PCI_DISCOVERY=auto IOMMU_BOOT=1 LOG_LEVEL=2 \
	  UEFI_LOADER="$(USB_HARDWARE_BUILD_DIR)/images/tunix-usb-shell.efi"

# Exact-board native storage qualification: read-only namespaces plus USB shell.
NVME_HARDWARE_BUILD_DIR ?= $(BUILD_DIR)/nvme-hardware
.PHONY: nvme-hardware-uefi
nvme-hardware-uefi:
	$(MAKE) disk-uefi check-gpr BUILD_DIR="$(NVME_HARDWARE_BUILD_DIR)" \
	  $(foreach option,$(DIAGNOSTIC_DISABLED_OPTIONS),$(option)=0) \
	  DIAGNOSTIC_BOOT=0 N100_HANDOFF=1 USB_BOOT=1 NVME_BOOT=1 NVME_READ_TEST=1 \
	  BUSYBOX=1 BASH=0 TASK_SCALE_COUNT=0 ACPI_NAMESPACE=1 ACPI_RUNTIME=1 ACPI_HARDWARE=1 \
	  PCI_DISCOVERY=auto IOMMU_BOOT=1 LOG_LEVEL=2 \
	  UEFI_LOADER="$(NVME_HARDWARE_BUILD_DIR)/images/tunix-nvme-readonly.efi"

# Deliberate native write qualification. UUIDs are exact raw-byte hex strings,
# never inferred from registry order or an attached controller's class code.
NVME_PERSIST_BUILD_DIR ?= $(BUILD_DIR)/nvme-persist
.PHONY: nvme-persist-uefi
nvme-persist-uefi:
	$(MAKE) disk-uefi check-gpr BUILD_DIR="$(NVME_PERSIST_BUILD_DIR)" \
	  $(foreach option,$(DIAGNOSTIC_DISABLED_OPTIONS),$(option)=0) \
	  DIAGNOSTIC_BOOT=0 N100_HANDOFF=1 USB_BOOT=1 NVME_BOOT=1 NVME_PERSIST_TEST=1 \
	  NVME_PERSIST_PARTUUID="$(NVME_PERSIST_PARTUUID)" NVME_PERSIST_FSUUID="$(NVME_PERSIST_FSUUID)" \
	  BUSYBOX=1 BASH=0 TASK_SCALE_COUNT=0 ACPI_NAMESPACE=1 ACPI_RUNTIME=1 ACPI_HARDWARE=1 \
	  PCI_DISCOVERY=auto IOMMU_BOOT=1 LOG_LEVEL=2 \
	  UEFI_LOADER="$(NVME_PERSIST_BUILD_DIR)/images/tunix-nvme-persist.efi"

# Installed native root: build only, preserving the destination disk and Linux boot.
N100_ROOT_BUILD_DIR ?= $(BUILD_DIR)/n100-root
.PHONY: n100-root-uefi
n100-root-uefi:
	$(MAKE) disk-uefi root-programs shared-libc check-gpr BUILD_DIR="$(N100_ROOT_BUILD_DIR)" \
	  $(foreach option,$(DIAGNOSTIC_DISABLED_OPTIONS),$(option)=0) \
	  DIAGNOSTIC_BOOT=0 N100_HANDOFF=1 USB_BOOT=1 NVME_BOOT=1 NVME_PERSIST_TEST=1 \
	  NVME_PERSIST_PARTUUID="$(NVME_PERSIST_PARTUUID)" NVME_PERSIST_FSUUID="$(NVME_PERSIST_FSUUID)" \
	  ROOT_DISK=1 ROOT_TRANSPORT=nvme ROOT_UNIT=1 ROOT_PARTITION=3 LOG_DISK=1 \
	  BUSYBOX=1 BASH=0 TASK_SCALE_COUNT=0 ACPI_NAMESPACE=1 ACPI_RUNTIME=1 ACPI_HARDWARE=1 \
	  PCI_DISCOVERY=auto IOMMU_BOOT=1 LOG_LEVEL=2 \
	  UEFI_LOADER="$(N100_ROOT_BUILD_DIR)/images/tunix-root.efi"

# Complete native NIC/USB/NVMe profile. Build only; deployment is explicit.
N100_NETWORK_BUILD_DIR ?= $(BUILD_DIR)/n100-network
.PHONY: n100-network-uefi
n100-network-uefi:
	$(MAKE) n100-root-uefi N100_ROOT_BUILD_DIR="$(N100_NETWORK_BUILD_DIR)" \
	  N100_HANDOFF=1 N100_NIC=1 USB_BOOT=1 \
	  NVME_PERSIST_PARTUUID="$(NVME_PERSIST_PARTUUID)" NVME_PERSIST_FSUUID="$(NVME_PERSIST_FSUUID)"

# Independent regular-file image. The Linux initramfs uses host modules matched
# against the selected bzImage release. Choose the firmware's removable entry.
SURVEY_BUILD_DIR ?= $(BUILD_DIR)/hardware-survey
SURVEY_LINUX_KERNEL ?= /boot/vmlinuz-$(shell uname -r)
SURVEY_IMAGE ?= $(SURVEY_BUILD_DIR)/images/tunix-survey.img
SURVEY_RESULTS_MIB ?= 256
SURVEY_PROFILE = HARDWARE_SURVEY=1 DIAGNOSTIC_BOOT=0 \
  $(filter-out ROOT_DISK=0,$(foreach option,$(DIAGNOSTIC_DISABLED_OPTIONS),$(option)=0)) \
  ROOT_DISK=1 ROOT_TRANSPORT=usb ROOT_PARTITION=2 USB_BOOT=1 ACPI_NAMESPACE=1 \
  ACPI_RUNTIME=1 ACPI_HARDWARE=1 PCI_DISCOVERY=auto IOMMU_BOOT=1 LOG_LEVEL=3 LOG_MIRROR=1 \
  N100_HANDOFF=0 N100_NIC=0 USB_START_TEST=0

.PHONY: hardware-survey-usb
hardware-survey-usb:
	+$(MAKE) kernel check-gpr BUILD_DIR="$(SURVEY_BUILD_DIR)" $(SURVEY_PROFILE)
	$(PYTHON) tools/make_survey_usb.py --linux "$(SURVEY_LINUX_KERNEL)" --grub-dir "$(GRUB_EFI_DIR)" \
	  --tunix "$(SURVEY_BUILD_DIR)/kernel/tunix.elf" --results-mib "$(SURVEY_RESULTS_MIB)" \
	  --output "$(SURVEY_IMAGE)" $(DIAGNOSTIC_LOG_FLAG)

.PHONY: test-hardware-survey-usb
test-hardware-survey-usb: hardware-survey-usb check-qemu
	$(PYTHON) tools/survey_usb_test.py --uefi --ovmf-code "$(OVMF_CODE)" --ovmf-vars "$(OVMF_VARS)" \
	  --image "$(SURVEY_IMAGE)" --output "$(SURVEY_BUILD_DIR)/qemu-results"

# A real GOP handoff on the same PCI GPU for both the physical VT and fatal path.
.PHONY: test-gpu-firmware-baseline
test-gpu-firmware-baseline: busybox-default-images diagnostic-uefi
	$(PYTHON) tools/keyboard_test.py --qemu "$(QEMU)" --machine q35 --virtio-display \
	  --uefi --ovmf-code "$(OVMF_CODE)" --ovmf-vars "$(OVMF_VARS)" \
	  --disk "$(BUILD_DIR)/busybox-default/images/tunix-uefi.img" --busybox --utf8-display \
	  --output "$(BUILD_DIR)/gpu-baseline/interactive" --cpu "$(QEMU_CPU)$(QEMU_WAIT_CPU)" \
	  $(if $(filter mwaitx,$(QEMU_WAIT_PROFILE)),--cpu-pm) --cpus 2 --memory "$(QEMU_MEMORY)" --timeout 180
	$(PYTHON) tools/diagnostic_screen_test.py --qemu "$(QEMU)" --virtio-display --inject-nmi \
	  --uefi --ovmf-code "$(OVMF_CODE)" --ovmf-vars "$(OVMF_VARS)" \
	  --disk "$(DIAGNOSTIC_BUILD_DIR)/images/tunix-uefi.img" --output "$(BUILD_DIR)/gpu-baseline/diagnostic" \
	  --cpu "$(QEMU_CPU)$(QEMU_WAIT_CPU)" $(if $(filter mwaitx,$(QEMU_WAIT_PROFILE)),--cpu-pm)
