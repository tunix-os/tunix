.PHONY: disk image images FORCE
disk image images: $(DISK_IMAGE)

# The size override is checked by the image builder even on incremental builds.
$(DISK_IMAGE): $(KERNEL_ELF) tools/make_disk.py mk/config.mk FORCE
	$(PYTHON) tools/make_disk.py --kernel "$(KERNEL_ELF)" --output "$@" \
	  --size-mb "$(DISK_SIZE_MB)" --grub-dir "$(GRUB_DIR)" --grub-mkimage "$(GRUB_MKIMAGE)"

UEFI_IMAGE := $(BUILD_DIR)/images/tunix-uefi.img
UEFI_LOADER ?=
GRUB_EFI_DIR ?= /usr/lib/grub/x86_64-efi
.PHONY: disk-uefi
disk-uefi: $(UEFI_IMAGE)
$(UEFI_IMAGE): $(KERNEL_ELF) tools/make_uefi.py FORCE
	$(PYTHON) tools/make_uefi.py --kernel "$(KERNEL_ELF)" --output "$@" \
	  --grub-dir "$(GRUB_EFI_DIR)" $(if $(UEFI_LOADER),--efi-output "$(UEFI_LOADER)") \
	  $(if $(filter 1,$(DIAGNOSTIC_BOOT)),--diagnostic)
