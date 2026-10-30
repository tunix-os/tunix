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
