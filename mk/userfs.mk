# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

USERFS_LINUX := $(BUILD_DIR)/tests/userfs-linux
USERFS_WORKERS ?= 1
.PHONY: test-userfs-linux
test-userfs-linux:
	@mkdir -p "$(USERFS_LINUX)"
	cp tests/userfs/Makefile tests/userfs/*.c "$(USERFS_LINUX)/"
	+$(MAKE) -C "$(USERFS_LINUX)" CC="$(or $(HOST_CC),cc)" CFLAGS="-O2 -pthread" all
	sh tests/userfs/linux.sh "$(USERFS_LINUX)" "$(USERFS_WORKERS)"

USERFS_DIR ?= $(BUILD_DIR)/userfs/$(ROOT_FS)
.PHONY: test-userfs test-userfs-uefi test-userfs-pressure benchmark-userfs userfs-images
test-userfs test-userfs-uefi test-userfs-pressure benchmark-userfs: check-qemu userfs-images
	$(PYTHON) tools/ahci_test.py --profile root --shell --shell-kind busybox --sdk-smoke \
	  --native-product userfs --vendor "$(IOMMU_TEST_VENDOR)" --memory-mib 8192 --one-disk \
	  $(if $(filter test-userfs-pressure,$@),--sdk-pressure) \
	  $(if $(filter benchmark-userfs,$@),--sdk-benchmark --vcpu-pins "$(SERVICE_BENCH_VCPU_CPUS)" --helper-cpus "$(SERVICE_BENCH_HELPER_CPUS)") \
	  $(if $(filter %-uefi,$@),--uefi) --ovmf-code "$(OVMF_CODE)" --ovmf-vars "$(OVMF_VARS)" \
	  --root-source "$(USERFS_DIR)/root.img" --executables "$(USERFS_DIR)/userspace" \
	  --disk "$(USERFS_DIR)/images/tunix$(if $(filter %-uefi,$@),-uefi).img" \
	  --output "$(USERFS_DIR)/$@-$(IOMMU_TEST_VENDOR)"

userfs-images:
	+GNU_PRODUCTS="$(or $(GNU_PRODUCTS),$(abspath $(GNU_CROSS_DIR)/products))" $(MAKE) disk disk-uefi root-reset \
	  BUILD_DIR="$(USERFS_DIR)" ROOT_IMAGE="$(abspath $(USERFS_DIR)/root.img)" \
	  ROOT_DISK=1 ROOT_TRANSPORT=ahci ROOT_SIZE_MB=768 ROOT_LOGIN_POLICY=autologin ROOT_BOOT_TEST=1 \
	  BUSYBOX=1 BASH=0 SELF_TESTS=0 SCHED_DEBUG=0 LTO_DEFAULT=1 PORTS=userfs-probe

.PHONY: test-userfs-ssh test-userfs-ssh-uefi
test-userfs-ssh test-userfs-ssh-uefi:
	+$(PYTHON) tools/openssh_fixture.py --build-dir "$(BUILD_DIR)" --vendor "$(IOMMU_TEST_VENDOR)" \
	  --userfs $(if $(filter %-uefi,$@),--uefi)
