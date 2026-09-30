.DEFAULT_GOAL := all
.DELETE_ON_ERROR:

include mk/config.mk
include mk/kernel.mk
include mk/images.mk
include mk/qemu.mk

.PHONY: all help clean check-tools
all: kernel

help:
	@printf '%s\n' \
	  'make                  Build the freestanding x86_64 kernel' \
	  'make kernel           Build only the kernel ELF' \
	  'make disk / image     Create a bootable raw disk; no filesystem' \
	  'make run              Boot raw disk in a QEMU window; serial in terminal' \
	  'make run-headless     Boot raw disk in terminal (Ctrl-a x exits)' \
	  'make debug            Boot raw disk paused with GDB server on :1234' \
	  'make smoke            Verify Hello world from the raw disk in QEMU' \
	  'make check-tools      Check tools for build, images, and QEMU' \
	  'make clean            Remove generated build artifacts' \
	  'Overrides: CROSS=x86_64-elf- QEMU_MEMORY=128M DISK_SIZE_MB=64'

check-tools:
	@for tool in "$(CXX)" "$(CC)" "$(LD)" "$(GRUB_FILE)" "$(GRUB_MKIMAGE)" "$(PYTHON)" "$(QEMU)"; do \
	  command -v "$$tool" >/dev/null || { echo "Missing tool: $$tool" >&2; exit 1; }; \
	done
	@test -f "$(GRUB_DIR)/boot.img" || { echo 'Missing GRUB i386-pc BIOS modules' >&2; exit 1; }
	@echo 'Build, image, and VM tools found.'

clean:
	$(PYTHON) tools/clean.py "$(BUILD_DIR)"
