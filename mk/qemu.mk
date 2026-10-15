# Shared across recursive builds and BUILD_DIR variants; never use the system QEMU.
override QEMU := $(abspath build/tools/qemu-build/qemu-system-x86_64)

.PHONY: qemu-build check-qemu
qemu-build:
	bash tools/build-qemu.sh

check-qemu:
	@test -x "$(QEMU)" || { echo 'Missing local QEMU 11: run make qemu-build first' >&2; exit 1; }
	@"$(QEMU)" --version | head -n 1 | grep -Fq 'version 11.1.2' || { echo 'Unexpected local QEMU version: run make qemu-build' >&2; exit 1; }

run qemu run-headless debug smoke: check-qemu

QEMU_MEMORY ?= 4096M

# Interactive launches expose host capabilities with hardware acceleration.
# CET execution needs KVM and QEMU 11 or newer. TCG is used for rejection tests.
QEMU_ACCEL ?= kvm
QEMU_CPU ?= host
QEMU_TEST_CPU ?= host,migratable=off
QEMU_TEST_ACCEL ?= kvm
QEMU_CPUS ?= 4
QEMU_FLAGS ?=
GDB_PORT ?= 1234

# No guest network is needed for bring-up. Serial remains available whether
# a graphical display is open or the guest is launched headlessly.
QEMU_COMMON := -machine pc -accel $(QEMU_ACCEL) -m $(QEMU_MEMORY) -cpu $(QEMU_CPU) -smp $(QEMU_CPUS) -no-reboot -no-shutdown -nic none
QEMU_DISK := -drive file=$(DISK_IMAGE),format=raw,if=ide,index=0 -boot c

.PHONY: run qemu run-headless debug smoke
run qemu: disk
	"$(QEMU)" $(QEMU_COMMON) $(QEMU_DISK) -serial mon:stdio $(QEMU_FLAGS)

run-headless: disk
	"$(QEMU)" $(QEMU_COMMON) $(QEMU_DISK) -display none -serial mon:stdio $(QEMU_FLAGS)

debug: disk
	"$(QEMU)" $(QEMU_COMMON) $(QEMU_DISK) -display none -serial mon:stdio \
	  -S -gdb tcp:127.0.0.1:$(GDB_PORT) $(QEMU_FLAGS)

smoke: disk
	$(PYTHON) tools/smoke.py --qemu "$(QEMU)" --disk "$(DISK_IMAGE)" \
	  --accel "$(QEMU_TEST_ACCEL)" --memory "$(QEMU_MEMORY)" --cpu "$(QEMU_TEST_CPU)" --cpus "$(QEMU_CPUS)"
