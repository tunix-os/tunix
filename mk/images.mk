.PHONY: disk image images FORCE
disk image images: $(DISK_IMAGE)

# The size override is checked by the image builder even on incremental builds.
$(DISK_IMAGE): $(KERNEL_ELF) tools/make_disk.py mk/config.mk FORCE
	$(PYTHON) tools/make_disk.py --kernel "$(KERNEL_ELF)" --output "$@" \
	  --size-mb "$(DISK_SIZE_MB)" --grub-dir "$(GRUB_DIR)" --grub-mkimage "$(GRUB_MKIMAGE)"
