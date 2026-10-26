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
# Keep native-only features such as invariant TSC visible.
QEMU_CPU ?= host,migratable=off
QEMU_TEST_CPU ?= host,migratable=off
QEMU_TEST_ACCEL ?= kvm
QEMU_CPUS ?= 4
QEMU_FLAGS ?=
GDB_PORT ?= 1234

# Interactive native-wait profile. Only mask unwanted features: host/KVM
# enumeration and libc's CPL3 probe still decide whether execution is usable.
QEMU_WAIT ?= auto
# Select a native launch profile; the emulator and libc still qualify execution.
# Keep old/local binaries usable during bootstrap without unknown properties.
QEMU_MWAITX_MASK := $(shell "$(QEMU)" -cpu help 2>/dev/null | grep -qw mwaitx && printf ',mwaitx=off')
QEMU_HOST_MWAITX := $(shell grep -m1 '^flags' /proc/cpuinfo 2>/dev/null | grep -qw mwaitx && printf yes)
QEMU_NATIVE_WAIT := $(if $(and $(QEMU_MWAITX_MASK),$(QEMU_HOST_MWAITX)),mwaitx,waitpkg)
QEMU_WAIT_PROFILE := $(if $(filter auto,$(QEMU_WAIT)),$(QEMU_NATIVE_WAIT),$(QEMU_WAIT))
ifeq ($(QEMU_WAIT_PROFILE),mwaitx)
QEMU_WAIT_CPU := ,waitpkg=off
QEMU_WAIT_FLAGS := -overcommit cpu-pm=on
else ifeq ($(QEMU_WAIT_PROFILE),waitpkg)
QEMU_WAIT_CPU := $(QEMU_MWAITX_MASK)
QEMU_WAIT_FLAGS := -overcommit cpu-pm=off
else ifeq ($(QEMU_WAIT_PROFILE),none)
QEMU_WAIT_CPU := $(QEMU_MWAITX_MASK),waitpkg=off
QEMU_WAIT_FLAGS := -overcommit cpu-pm=off
else
$(error QEMU_WAIT must be auto, mwaitx, waitpkg, or none)
endif

# No guest network is needed for bring-up. Serial remains available whether
# a graphical display is open or the guest is launched headlessly.
QEMU_COMMON := -machine pc -accel $(QEMU_ACCEL) -m $(QEMU_MEMORY) -cpu $(QEMU_CPU)$(QEMU_WAIT_CPU) $(QEMU_WAIT_FLAGS) -smp $(QEMU_CPUS) -no-reboot -no-shutdown -nic none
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

OVMF_CODE ?= /usr/share/OVMF/OVMF_CODE_4M.fd
OVMF_VARS ?= /usr/share/OVMF/OVMF_VARS_4M.fd
.PHONY: run-uefi run-uefi-headless debug-uefi
run-uefi run-uefi-headless debug-uefi: check-qemu disk-uefi

run-uefi run-uefi-headless debug-uefi:
	$(PYTHON) tools/run_uefi.py --ovmf-code "$(OVMF_CODE)" --ovmf-vars "$(OVMF_VARS)" -- \
	  "$(QEMU)" $(QEMU_COMMON) -drive file=$(UEFI_IMAGE),format=raw,if=ide,index=0 -boot c \
	  -serial mon:stdio $(if $(filter run-uefi-headless debug-uefi,$@),-display none) \
	  $(if $(filter debug-uefi,$@),-S -gdb tcp:127.0.0.1:$(GDB_PORT)) $(QEMU_FLAGS)

.PHONY: smoke-uefi test-uefi
smoke-uefi test-uefi: check-qemu disk-uefi
	$(PYTHON) tools/smoke.py --disk "$(UEFI_IMAGE)" --uefi \
	  --ovmf-code "$(OVMF_CODE)" --ovmf-vars "$(OVMF_VARS)" \
	  --accel "$(QEMU_TEST_ACCEL)" --cpu "$(QEMU_TEST_CPU)" --cpus "$(QEMU_CPUS)" \
	  --memory "$(QEMU_MEMORY)" --timeout 180 --expect '$(if $(filter 1,$(BASH)),tunix$$ ,keytest: ready>)' \
	  --require 'firmware=UEFI display=RGB'

.PHONY: test-keyboard-uefi
test-keyboard-uefi: check-qemu disk-uefi
	$(PYTHON) tools/keyboard_test.py --disk "$(UEFI_IMAGE)" --uefi \
	  --ovmf-code "$(OVMF_CODE)" --ovmf-vars "$(OVMF_VARS)" \
	  --cpu "$(QEMU_TEST_CPU)" --cpus "$(QEMU_CPUS)" --timeout 180 \
	  $(if $(filter 1,$(BASH)),--bash)
