# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2027 Tunix contributors

# Host tools are shared by compiler revisions across SDK workspaces.
# A prebuilt tpkg hit never needs the LLVM source or host binaries.
export LLVM_DIR ?= $(abspath $(BUILD_DIR)/llvm)
LLVM_PORTS = clang llvm lld llvm-23-dev libclang-23-dev
.PHONY: llvm-cross llvm
llvm-cross:
	+$(PYTHON) -B tools/llvm_build.py
llvm:
	+$(MAKE) ports-stage BUILD_DIR="$(LLVM_DIR)/target" \
	  LTO_DEFAULT=1 SELF_TESTS=0 SCHED_DEBUG=0 PORTS="$(LLVM_PORTS)"

.PHONY: llvm-vm test-llvm test-llvm-uefi
llvm-vm:
	+$(MAKE) disk disk-uefi root-programs check-gpr sdk BUILD_DIR="$(LLVM_DIR)/vm" \
	  $(RUST_VM_FLAGS) USER_LTO=1 KERNEL_LTO=1

test-llvm test-llvm-uefi: llvm llvm-vm
	$(PYTHON) -B tools/rust/guest.py --product llvm --sdk "$(LLVM_DIR)/vm/sdk" \
	  --vendor "$(IOMMU_TEST_VENDOR)" $(if $(filter %-uefi,$@),--uefi) "$(LLVM_DIR)" \
	  "$(LLVM_DIR)/target/ports-root" tests/llvm/native.sh --workload-mib 512
