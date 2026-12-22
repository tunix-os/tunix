# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

.PHONY: disk image images FORCE
disk image images: $(DISK_IMAGE)
KERNEL_LOG_BUF_LEN ?=
DIAGNOSTIC_LOG_BUF_LEN ?=
DIAGNOSTIC_LOG_FLAG = $(if $(DIAGNOSTIC_LOG_BUF_LEN),--diagnostic-log-buf-len "$(DIAGNOSTIC_LOG_BUF_LEN)")

# The size override is checked by the image builder even on incremental builds.
$(DISK_IMAGE): $(KERNEL_ELF) tools/make_disk.py mk/config.mk FORCE
	$(PYTHON) tools/make_disk.py --kernel "$(KERNEL_ELF)" --output "$@" \
	  --size-mb "$(DISK_SIZE_MB)" --grub-dir "$(GRUB_DIR)" --grub-mkimage "$(GRUB_MKIMAGE)" \
	  $(if $(KERNEL_LOG_BUF_LEN),--log-buf-len "$(KERNEL_LOG_BUF_LEN)") $(DIAGNOSTIC_LOG_FLAG)

UEFI_IMAGE := $(BUILD_DIR)/images/tunix-uefi.img
UEFI_GFXPAYLOAD ?= 1920x1080x32,1280x720x32,800x600x32,auto
UEFI_LOADER ?=
GRUB_EFI_DIR ?= /usr/lib/grub/x86_64-efi
.PHONY: disk-uefi
disk-uefi: $(UEFI_IMAGE)
$(UEFI_IMAGE): $(KERNEL_ELF) tools/make_uefi.py FORCE
	$(PYTHON) tools/make_uefi.py --kernel "$(KERNEL_ELF)" --output "$@" \
	  $(if $(filter 1,$(QEMU_GPU)),--virtio-gpu) --gfxpayload "$(UEFI_GFXPAYLOAD)" $(if $(UEFI_ROOT_SOURCE),--root-source "$(UEFI_ROOT_SOURCE)") --grub-dir "$(GRUB_EFI_DIR)" $(if $(UEFI_LOADER),--efi-output "$(UEFI_LOADER)") \
	  $(if $(filter 1,$(DIAGNOSTIC_BOOT)),--diagnostic) $(if $(KERNEL_LOG_BUF_LEN),--log-buf-len "$(KERNEL_LOG_BUF_LEN)") $(DIAGNOSTIC_LOG_FLAG)
