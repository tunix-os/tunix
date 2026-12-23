# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

FS_SYNC ?= 0
CPPFLAGS += -DTUNIX_FS_SYNC=$(FS_SYNC)
COMPAT_TEST ?= 0
CPPFLAGS += -DTUNIX_COMPAT_TEST=$(COMPAT_TEST)
# Disk-root mutation smoke is an explicit fixture, never part of normal boot.
DIAGNOSTIC_BOOT ?= 0
CPPFLAGS += -DTUNIX_DIAGNOSTIC_BOOT=$(DIAGNOSTIC_BOOT)
HARDWARE_SURVEY ?= 0
ifeq ($(filter $(HARDWARE_SURVEY),0 1),)
$(error HARDWARE_SURVEY must be 0 or 1)
endif
CPPFLAGS += -DTUNIX_HARDWARE_SURVEY=$(HARDWARE_SURVEY)
ROOT_BOOT_TEST ?= 0
USER_TEST ?= 0
KASLR ?= 1
ifeq ($(filter $(KASLR),0 1),)
$(error KASLR must be 0 or 1)
endif
KASLR_PHYSICAL ?= $(KASLR)
ifeq ($(filter $(KASLR_PHYSICAL),0 1),)
$(error KASLR_PHYSICAL must be 0 or 1)
endif
CPPFLAGS += -DTUNIX_KASLR=$(KASLR) -DTUNIX_KASLR_PHYSICAL=$(KASLR_PHYSICAL)
USER_ASLR ?= 1
ifeq ($(filter $(USER_ASLR),0 1),)
$(error USER_ASLR must be 0 or 1)
endif
CPPFLAGS += -DTUNIX_USER_ASLR=$(USER_ASLR)
ROOT_DISK ?= 0
ROOT_TRANSPORT ?= ahci
ifeq ($(filter $(ROOT_TRANSPORT),ahci nvme usb),)
$(error ROOT_TRANSPORT must be ahci, nvme or usb)
endif
ROOT_UNIT ?= $(if $(filter nvme,$(ROOT_TRANSPORT)),1,0)
ROOT_PARTITION ?= 1
ROOT_SEGMENT ?= 0
ROOT_BUS ?= -1
ROOT_SLOT ?= 0
ROOT_FUNCTION ?= 0
CPPFLAGS += -DTUNIX_ROOT_DISK=$(ROOT_DISK) -DTUNIX_ROOT_NVME=$(if $(filter nvme,$(ROOT_TRANSPORT)),1,0) \
 -DTUNIX_ROOT_USB=$(if $(filter usb,$(ROOT_TRANSPORT)),1,0) -DTUNIX_ROOT_UNIT=$(ROOT_UNIT) -DTUNIX_ROOT_PARTITION=$(ROOT_PARTITION) \
 -DTUNIX_ROOT_SEGMENT=$(ROOT_SEGMENT) -DTUNIX_ROOT_BUS=$(ROOT_BUS) \
 -DTUNIX_ROOT_SLOT=$(ROOT_SLOT) -DTUNIX_ROOT_FUNCTION=$(ROOT_FUNCTION)
ifeq ($(ROOT_DISK),1)
ifeq ($(ROOT_TRANSPORT),nvme)
NVME_BOOT ?= 1
else ifeq ($(ROOT_TRANSPORT),usb)
USB_BOOT ?= 1
else
AHCI_BOOT ?= 1
endif
ifneq ($(EXT2_TEST)$(FAT32_TEST),)
ifneq ($(filter 1,$(EXT2_TEST) $(FAT32_TEST)),)
$(error ROOT_DISK and filesystem fixtures are separate profiles)
endif
endif
endif
FAT32_WRITE_TEST ?= 0
CPPFLAGS += -DTUNIX_FAT32_WRITE_TEST=$(FAT32_WRITE_TEST)
ifeq ($(FAT32_WRITE_TEST),1)
ifneq ($(FAT32_TEST),1)
$(error FAT32_WRITE_TEST requires FAT32_TEST=1)
endif
endif
PRIV_EXEC_TEST ?= 0
CPPFLAGS += -DTUNIX_PRIV_EXEC_TEST=$(PRIV_EXEC_TEST)
ifeq ($(PRIV_EXEC_TEST),1)
ifneq ($(EXT2_WRITE_TEST),1)
$(error PRIV_EXEC_TEST requires EXT2_WRITE_TEST=1)
endif
endif
EXT2_WRITE_TEST ?= 0
CPPFLAGS += -DTUNIX_EXT2_WRITE_TEST=$(EXT2_WRITE_TEST)
ifeq ($(EXT2_WRITE_TEST),1)
ifneq ($(EXT2_TEST),1)
$(error EXT2_WRITE_TEST requires EXT2_TEST=1)
endif
endif
DISK_EXEC_TEST ?= 0
CPPFLAGS += -DTUNIX_DISK_EXEC_TEST=$(DISK_EXEC_TEST)
ifeq ($(DISK_EXEC_TEST),1)
ifneq ($(EXT2_TEST),1)
$(error DISK_EXEC_TEST requires EXT2_TEST=1)
endif
endif
EXT2_TEST ?= 0
CPPFLAGS += -DTUNIX_EXT2_TEST=$(EXT2_TEST)
ifeq ($(EXT2_TEST),1)
ifneq ($(AHCI_BOOT)$(AHCI_TEST),11)
ifneq ($(NVME_BOOT),1)
$(error EXT2_TEST requires AHCI_BOOT=1 AHCI_TEST=1 or NVME_BOOT=1)
endif
endif
ifeq ($(FAT32_TEST),1)
$(error EXT2_TEST and FAT32_TEST are separate fixtures)
endif
endif
FAT32_TEST ?= 0
CPPFLAGS += -DTUNIX_FAT32_TEST=$(FAT32_TEST)
ifeq ($(FAT32_TEST),1)
ifneq ($(AHCI_BOOT)$(AHCI_TEST),11)
ifneq ($(NVME_BOOT),1)
$(error FAT32_TEST requires AHCI_BOOT=1 AHCI_TEST=1 or NVME_BOOT=1)
endif
endif
endif
AHCI_BOOT ?= 0
AHCI_TEST ?= 0
NVME_BOOT ?= 0
NVME_TEST ?= 0
NVME_READ_TEST ?= 0
NVME_PERSIST_TEST ?= 0
NVME_PERSIST_PARTUUID ?=
NVME_PERSIST_FSUUID ?=
CPPFLAGS += -DTUNIX_NVME_PERSIST_TEST=$(NVME_PERSIST_TEST)
ifeq ($(NVME_PERSIST_TEST),1)
CPPFLAGS += -DTUNIX_NVME_PERSIST_PARTUUID='"$(NVME_PERSIST_PARTUUID)"' \
  -DTUNIX_NVME_PERSIST_FSUUID='"$(NVME_PERSIST_FSUUID)"'
endif
CPPFLAGS += -DTUNIX_NVME_BOOT=$(NVME_BOOT) -DTUNIX_NVME_TEST=$(NVME_TEST) -DTUNIX_NVME_READ_TEST=$(NVME_READ_TEST)
CPPFLAGS += -DTUNIX_AHCI_BOOT=$(AHCI_BOOT) -DTUNIX_AHCI_TEST=$(AHCI_TEST)
PCI_BOOT_ALLOCATE ?= 0
CPPFLAGS += -DTUNIX_PCI_BOOT_ALLOCATE=$(PCI_BOOT_ALLOCATE)
PCI_INTX_TEST ?= 0
CPPFLAGS += -DTUNIX_PCI_INTX_TEST=$(PCI_INTX_TEST)
ifeq ($(PCI_INTX_TEST),1)
ifneq ($(IOMMU_INTERRUPT_LAB),1)
$(error PCI_INTX_TEST requires IOMMU_INTERRUPT_LAB=1)
endif
ifeq ($(IOMMU_USER_LAB),1)
$(error PCI_INTX_TEST excludes IOMMU_USER_LAB)
endif
endif
# Reviewed modern NIC capacity; actual negotiation may fall back to one pair.
# Runtime worker integration opts into larger values explicitly during N7.
NIC_QUEUE_PAIRS ?= 0
CPPFLAGS += -DTUNIX_NIC_QUEUE_PAIRS=$(NIC_QUEUE_PAIRS)
NIC_BOOT_TEST ?= 0
NIC_MULTI_TEST ?= 0
NETWORK_OWNERS ?= 2
# Owner partition geometry is bounded by the wire IPv4 identification space.
NETWORK_OWNER_COUNTS := 1 2 4 8 16 32 64 128 256 512 1024 2048 4096 8192 16384 32768 65536
# Diagnostic workers cross CPUs and exercise a timer before entering their loop.
WORKER_MIGRATION_TEST ?= 0
ifneq ($(filter $(WORKER_MIGRATION_TEST),0 1),$(WORKER_MIGRATION_TEST))
$(error WORKER_MIGRATION_TEST must be 0 or 1)
endif
CPPFLAGS += -DTUNIX_WORKER_MIGRATION_TEST=$(WORKER_MIGRATION_TEST)
# Explicit comparison knobs; production defaults change only after measurement.
NETWORK_DIRECT_SPINS ?= 1
NIC_QUEUE_ENTRIES ?= 0
NIC_BATCH ?= 0
NIC_SHARED_EVENTS ?= 1
ifeq ($(filter $(NIC_SHARED_EVENTS),0 1),)
$(error NIC_SHARED_EVENTS must be 0 or 1)
endif
NETWORK_CHECKSUM_AVX2 ?= 1
ifeq ($(filter $(NETWORK_DIRECT_SPINS),1 4 8 32 128),)
$(error NETWORK_DIRECT_SPINS must be 1, 4, 8, 32 or 128)
endif
ifeq ($(filter $(NIC_BATCH),0 1),)
$(error NIC_BATCH must be 0 or 1)
endif
ifeq ($(filter $(NETWORK_CHECKSUM_AVX2),0 1),)
$(error NETWORK_CHECKSUM_AVX2 must be 0 or 1)
endif
NETWORK_BENCH_FAMILY ?= 4
ifeq ($(filter $(NETWORK_BENCH_FAMILY),4 6),)
$(error NETWORK_BENCH_FAMILY must be 4 or 6)
endif
NETWORK_BENCHMARK ?= 0
NETWORK_BENCH_WAIT ?= 3
ifeq ($(filter $(NETWORK_BENCHMARK),0 1),)
$(error NETWORK_BENCHMARK must be 0 or 1)
endif
ifeq ($(filter $(NETWORK_BENCH_WAIT),3 4),)
$(error NETWORK_BENCH_WAIT must be MWAITX=3 or WAITPKG=4)
endif
ifeq ($(filter $(NETWORK_OWNERS),$(NETWORK_OWNER_COUNTS)),)
$(error NETWORK_OWNERS must be a positive power of two up to 65536)
endif
ifeq ($(NIC_MULTI_TEST),1)
ifneq ($(NIC_BOOT_TEST),1)
$(error NIC_MULTI_TEST requires NIC_BOOT_TEST=1)
endif
endif
NIC_LAB ?= 0
CPPFLAGS += -DTUNIX_NIC_LAB=$(NIC_LAB)
ifeq ($(NIC_LAB),1)
ifneq ($(IOMMU_USER_LAB),1)
$(error NIC_LAB=1 requires IOMMU_USER_LAB=1)
endif
ifneq ($(filter 1,$(IOMMU_QUEUE_TEST) $(IOMMU_RETIRE_TEST) $(IOMMU_FAULT_OVERFLOW)),)
$(error NIC_LAB=1 excludes EDU fault-injection profiles)
endif
endif
# Smaller values qualify fenced DMA enrollment using existing small NIC arenas.
DEVICE_DMA_BATCH_PAGES ?= 32
ifeq ($(filter $(DEVICE_DMA_BATCH_PAGES),1 2 4 8 16 32),)
$(error DEVICE_DMA_BATCH_PAGES must be 1, 2, 4, 8, 16 or 32)
endif
CPPFLAGS += -DTUNIX_DEVICE_DMA_BATCH_PAGES=$(DEVICE_DMA_BATCH_PAGES)
IOMMU_QUEUE_TEST ?= 0
CPPFLAGS += -DTUNIX_IOMMU_QUEUE_TEST=$(IOMMU_QUEUE_TEST)
ifeq ($(IOMMU_QUEUE_TEST),1)
ifneq ($(IOMMU_USER_LAB),1)
$(error IOMMU_QUEUE_TEST=1 requires IOMMU_USER_LAB=1)
endif
ifneq ($(filter 1,$(IOMMU_RETIRE_TEST) $(IOMMU_FAULT_OVERFLOW)),)
$(error IOMMU_QUEUE_TEST=1 excludes retirement and fatal-overflow injection)
endif
endif
IOMMU_RETIRE_TEST ?= 0
CPPFLAGS += -DTUNIX_IOMMU_RETIRE_TEST=$(IOMMU_RETIRE_TEST)
ifeq ($(IOMMU_RETIRE_TEST),1)
ifneq ($(IOMMU_USER_LAB),1)
$(error IOMMU_RETIRE_TEST=1 requires IOMMU_USER_LAB=1)
endif
endif
IOMMU_USER_LAB ?= 0
CPPFLAGS += -DTUNIX_IOMMU_USER_LAB=$(IOMMU_USER_LAB)
ifeq ($(IOMMU_USER_LAB),1)
ifneq ($(IOMMU_INTERRUPT_LAB),1)
$(error IOMMU_USER_LAB=1 requires IOMMU_INTERRUPT_LAB=1)
endif
endif
# Native x86_64 GCC works without host libc. Cross compilers are also supported.
ARCH ?= x86_64
ifneq ($(ARCH),x86_64)
$(error Only ARCH=x86_64 is currently implemented)
endif
CROSS ?=
ifeq ($(origin CC),default)
CC := $(CROSS)gcc
endif
ifeq ($(origin CXX),default)
CXX := $(CROSS)g++
endif
ifeq ($(origin LD),default)
LD := $(CROSS)ld
endif
PYTHON ?= python3
OBJDUMP ?= $(CROSS)objdump
GRUB_FILE ?= grub-file
GRUB_MKIMAGE ?= grub-mkimage
GRUB_DIR ?= /usr/lib/grub/i386-pc
BUILD_DIR ?= build
DISK_SIZE_MB ?= 128

CPPFLAGS += -Iinclude -Ikernel/include

# Debug/test controls remain separate from the hardware admission contract.
# Forced backends exercise fallback code; they do not lower the required ISA.
LOG_LEVEL ?= 2
LOG_MIRROR ?= 1
LOG_TEST ?= 0
LOG_DISK ?= 0
CPPFLAGS += -DTUNIX_LOG_DISK=$(LOG_DISK)
# Preserve explicit legacy BASH=0/1 profiles used by diagnostic runners.
# With no shell override, install and launch BusyBox. BUSYBOX=0 selects keytest.
ifeq ($(origin BASH),undefined)
BUSYBOX ?= 1
else
BUSYBOX ?= 0
endif
BASH ?= 0
ifeq ($(BUSYBOX)$(BASH),11)
$(error Select either BUSYBOX=1 or BASH=1, not both)
endif
INIT_SHELL := $(if $(filter 1,$(BUSYBOX)),busybox,$(if $(filter 1,$(BASH)),bash,keytest))
PROCESS_INFO_TEST ?= 0
POWER_TEST ?= 0
USB_RUNTIME_TEST ?= 0
CPPFLAGS += -DTUNIX_USB_RUNTIME_TEST=$(USB_RUNTIME_TEST)
USB_BOOT ?= 0
CPPFLAGS += -DTUNIX_USB_BOOT=$(USB_BOOT)
USB_START_TEST ?= 0
CPPFLAGS += -DTUNIX_USB_START_TEST=$(USB_START_TEST)
INTEL_DISPLAY_RECOVERY_TEST ?= 0
ifneq ($(filter $(INTEL_DISPLAY_RECOVERY_TEST),0 1 2 3),$(INTEL_DISPLAY_RECOVERY_TEST))
$(error INTEL_DISPLAY_RECOVERY_TEST must be 0 off, 1 pending flip loss, 2 fatal scanout or 3 paired timing)
endif
CPPFLAGS += -DTUNIX_INTEL_DISPLAY_RECOVERY_TEST=$(INTEL_DISPLAY_RECOVERY_TEST)
N100_HANDOFF ?= 0
N100_NIC ?= 0
# Compatibility alias for existing deployment scripts. Hardware matching is runtime.
RTL8169_DRIVER ?= $(N100_NIC)
N100_NIC_TEST ?= 0
ifneq ($(filter $(N100_NIC_TEST),0 1),$(N100_NIC_TEST))
$(error N100_NIC_TEST must be 0 or 1)
endif
ifeq ($(N100_NIC_TEST),1)
ifeq ($(filter n100-network-uefi,$(MAKECMDGOALS)),)
ifneq ($(RTL8169_DRIVER),1)
$(error N100_NIC_TEST requires RTL8169_DRIVER=1)
endif
endif
endif
CPPFLAGS += -DTUNIX_RTL8169_DRIVER=$(RTL8169_DRIVER)
ifneq ($(filter $(RTL8169_DRIVER),0 1),$(RTL8169_DRIVER))
$(error RTL8169_DRIVER must be 0 or 1)
endif
CPPFLAGS += -DTUNIX_N100_HANDOFF=$(N100_HANDOFF)
IOMMU_BOOT ?= 1
CPPFLAGS += -DTUNIX_IOMMU_BOOT=$(IOMMU_BOOT)
# Laboratory activation is independent of read-only firmware discovery.
IOMMU_FAULT_OVERFLOW ?= 0
CPPFLAGS += -DTUNIX_IOMMU_FAULT_OVERFLOW=$(IOMMU_FAULT_OVERFLOW)
ifeq ($(IOMMU_FAULT_OVERFLOW),1)
ifneq ($(IOMMU_INTERRUPT_LAB),1)
$(error IOMMU_FAULT_OVERFLOW=1 requires IOMMU_INTERRUPT_LAB=1)
endif
endif
IOMMU_INTERRUPT_LAB ?= 0
CPPFLAGS += -DTUNIX_IOMMU_INTERRUPT_LAB=$(IOMMU_INTERRUPT_LAB)
ifeq ($(IOMMU_INTERRUPT_LAB),1)
ifneq ($(IOMMU_LAB),1)
$(error IOMMU_INTERRUPT_LAB=1 requires IOMMU_LAB=1)
endif
endif
IOMMU_LAB ?= 0
CPPFLAGS += -DTUNIX_IOMMU_LAB=$(IOMMU_LAB)
ifeq ($(IOMMU_LAB),1)
ifneq ($(PCI_RESOURCES),1)
$(error IOMMU_LAB=1 requires PCI_RESOURCES=1)
endif
endif
PCI_DISCOVERY ?= auto
ACPI_RUNTIME ?= $(ACPI_NAMESPACE)
ACPI_RUNTIME_TEST ?= 0
ACPI_STORM_TEST ?= 0
CPPFLAGS += -DTUNIX_ACPI_STORM_TEST=$(ACPI_STORM_TEST)
ACPI_HARDWARE ?= $(ACPI_RUNTIME)
CPPFLAGS += -DTUNIX_ACPI_HARDWARE=$(ACPI_HARDWARE)
CPPFLAGS += -DTUNIX_ACPI_RUNTIME=$(ACPI_RUNTIME) -DTUNIX_ACPI_RUNTIME_TEST=$(ACPI_RUNTIME_TEST)
ACPI_NAMESPACE ?= $(if $(filter off,$(PCI_DISCOVERY)),0,1)
PCI_RESOURCES ?= 0
CPPFLAGS += -DTUNIX_PCI_RESOURCES=$(PCI_RESOURCES)
ifeq ($(PCI_RESOURCES),1)
ifneq ($(ACPI_NAMESPACE),1)
$(error PCI_RESOURCES=1 requires ACPI_NAMESPACE=1)
endif
ifneq ($(PCI_DISCOVERY),ecam)
$(error PCI_RESOURCES=1 requires PCI_DISCOVERY=ecam)
endif
endif
CPPFLAGS += -DTUNIX_ACPI_NAMESPACE=$(ACPI_NAMESPACE)
ifeq ($(ACPI_RUNTIME),1)
ifneq ($(ACPI_NAMESPACE),1)
$(error ACPI_RUNTIME=1 requires ACPI_NAMESPACE=1)
endif
endif
ifeq ($(ACPI_RUNTIME_TEST),1)
ifneq ($(ACPI_RUNTIME),1)
$(error ACPI_RUNTIME_TEST=1 requires ACPI_RUNTIME=1)
endif
endif
ifeq ($(ACPI_HARDWARE),1)
ifneq ($(ACPI_RUNTIME),1)
$(error ACPI_HARDWARE=1 requires ACPI_RUNTIME=1)
endif
endif
ifeq ($(ACPI_STORM_TEST),1)
ifneq ($(ACPI_HARDWARE),1)
$(error ACPI_STORM_TEST requires ACPI_HARDWARE=1)
endif
endif
ifeq ($(filter $(ACPI_HARDWARE),0 1),)
$(error ACPI_HARDWARE must be 0 or 1)
endif
ifeq ($(filter $(PCI_DISCOVERY),off auto ecam legacy),)
$(error PCI_DISCOVERY must be off, auto, ecam or legacy)
endif
CPPFLAGS += -DTUNIX_PCI_DISCOVERY=$(if $(filter ecam,$(PCI_DISCOVERY)),1,$(if $(filter legacy,$(PCI_DISCOVERY)),2,$(if $(filter auto,$(PCI_DISCOVERY)),3,0)))
SERVICE_DEMO ?= 0
SERVICE_BENCHMARK ?= 0
CPPFLAGS += -DTUNIX_BASH=$(BASH) -DTUNIX_BUSYBOX=$(BUSYBOX)
SELF_TESTS ?= 1
SCHED_DEBUG ?= 1
SCHED_POLICY ?= eevdf
# Zero derives capacity from the boot memory map. Nonzero overrides are for
# explicit workload/pressure profiles.
TASK_THREAD_LIMIT ?= 0
TASK_PROCESS_LIMIT ?= 0
TASK_MEMORY_MIB ?= 0
TASK_SCALE_COUNT ?= 0
TASK_SCALE_ROUNDS ?= 2
CPPFLAGS += -DTUNIX_TASK_THREAD_LIMIT=$(TASK_THREAD_LIMIT)
CPPFLAGS += -DTUNIX_TASK_PROCESS_LIMIT=$(TASK_PROCESS_LIMIT) -DTUNIX_TASK_MEMORY_MIB=$(TASK_MEMORY_MIB)
SCHED_PROTECT_NS ?= 50000
SCHED_LLC_ASSIST ?= 1
SCHED_TOPOLOGY ?= 1
SCHED_GROUP_LLC ?= 0
SCHED_WORKLOAD_GROUPS ?= $(if $(filter eevdf,$(SCHED_POLICY)),1,0)
ifeq ($(SCHED_WORKLOAD_GROUPS),1)
ifneq ($(SCHED_POLICY),eevdf)
$(error SCHED_WORKLOAD_GROUPS requires SCHED_POLICY=eevdf)
endif
endif
CPPFLAGS += -DTUNIX_SCHED_WORKLOAD_GROUPS=$(SCHED_WORKLOAD_GROUPS)
CPPFLAGS += -DTUNIX_SCHED_TOPOLOGY=$(SCHED_TOPOLOGY) -DTUNIX_SCHED_GROUP_LLC=$(SCHED_GROUP_LLC)
CPPFLAGS += -DTUNIX_SCHED_LLC_ASSIST=$(SCHED_LLC_ASSIST)
SCHED_WAKE_PROFILE ?= 0
ifeq ($(filter $(SCHED_WAKE_PROFILE),0 1),)
$(error SCHED_WAKE_PROFILE must be 0 or 1)
endif
CPPFLAGS += -DTUNIX_SCHED_WAKE_PROFILE=$(SCHED_WAKE_PROFILE)
KEY_LATENCY_PROFILE ?= 0
ifeq ($(KEY_LATENCY_PROFILE),1)
ifneq ($(SCHED_WAKE_PROFILE),1)
$(error KEY_LATENCY_PROFILE requires SCHED_WAKE_PROFILE=1)
endif
CPPFLAGS += -DTUNIX_KEY_LATENCY_PROFILE=1
endif
CPPFLAGS += -DTUNIX_SCHED_PROTECT_NS=$(SCHED_PROTECT_NS)
ifeq ($(filter $(SCHED_POLICY),fifo eevdf eevdf-shared),)
$(error SCHED_POLICY must be fifo, eevdf or eevdf-shared)
endif
CPPFLAGS += -DTUNIX_SCHED_SHARED=$(if $(filter eevdf-shared,$(SCHED_POLICY)),1,0)
CPPFLAGS += -DTUNIX_SCHED_EEVDF=$(if $(filter eevdf,$(SCHED_POLICY)),1,0)
FORCE_FXSAVE ?= 0
FORCE_XSAVE ?= 0
FORCE_XSAVEC ?= 0
FORCE_MSR_TLS ?= 0
FORCE_XAPIC ?= 0
FORCE_REFERENCE_CLOCK ?= 0
FORCE_COUNTDOWN ?= 0
PERF_TESTS ?= 0
IPC_BENCHMARK ?= 0
SCHED_BENCHMARK ?= 0
SCHED_EXTENDED ?= 0
CPPFLAGS += -DTUNIX_SCHED_EXTENDED=$(SCHED_EXTENDED)
MONITOR_IDLE ?= 1

# Reject inconsistent overrides early rather than building a partially selected
# xstate backend or silently accepting an invalid boolean option.
ifeq ($(filter $(LOG_LEVEL),0 1 2 3 4),)
$(error LOG_LEVEL must be 0 (error) through 4 (trace))
endif
$(foreach option,FS_SYNC COMPAT_TEST LOG_TEST LOG_DISK LOG_MIRROR PROCESS_INFO_TEST POWER_TEST USB_RUNTIME_TEST USB_BOOT USB_START_TEST N100_HANDOFF USER_TEST ROOT_BOOT_TEST ROOT_DISK FAT32_WRITE_TEST PRIV_EXEC_TEST EXT2_WRITE_TEST DISK_EXEC_TEST EXT2_TEST FAT32_TEST AHCI_BOOT AHCI_TEST NVME_BOOT NVME_TEST NVME_READ_TEST NVME_PERSIST_TEST PCI_BOOT_ALLOCATE PCI_INTX_TEST NIC_BOOT_TEST NIC_MULTI_TEST IOMMU_BOOT NIC_LAB IOMMU_QUEUE_TEST ACPI_STORM_TEST ACPI_RUNTIME ACPI_RUNTIME_TEST IOMMU_RETIRE_TEST IOMMU_USER_LAB IOMMU_FAULT_OVERFLOW IOMMU_INTERRUPT_LAB IOMMU_LAB PCI_RESOURCES ACPI_NAMESPACE BUSYBOX BASH SERVICE_DEMO SERVICE_BENCHMARK SELF_TESTS SCHED_DEBUG SCHED_LLC_ASSIST SCHED_TOPOLOGY SCHED_GROUP_LLC SCHED_WORKLOAD_GROUPS PERF_TESTS IPC_BENCHMARK SCHED_BENCHMARK SCHED_EXTENDED MONITOR_IDLE FORCE_FXSAVE FORCE_XSAVE FORCE_XSAVEC FORCE_MSR_TLS FORCE_XAPIC FORCE_REFERENCE_CLOCK FORCE_COUNTDOWN,$(if $(filter $($(option)),0 1),,$(error $(option) must be 0 or 1)))
ifeq ($(SCHED_BENCHMARK),1)
ifneq ($(PERF_TESTS),1)
$(error SCHED_BENCHMARK requires PERF_TESTS=1)
endif
endif
ifneq ($(words $(filter 1,$(FORCE_FXSAVE) $(FORCE_XSAVE) $(FORCE_XSAVEC))),0)
ifneq ($(words $(filter 1,$(FORCE_FXSAVE) $(FORCE_XSAVE) $(FORCE_XSAVEC))),1)
$(error Select only one forced extended-state backend)
endif
endif
CPPFLAGS += -DTUNIX_LOG_TEST=$(LOG_TEST) -DTUNIX_LOG_MIRROR=$(LOG_MIRROR) -DTUNIX_LOG_LEVEL=$(LOG_LEVEL) -DTUNIX_SELF_TESTS=$(SELF_TESTS)
CPPFLAGS += -DTUNIX_SCHED_DEBUG=$(SCHED_DEBUG)
CPPFLAGS += -DTUNIX_PERF_TESTS=$(PERF_TESTS)
CPPFLAGS += -DTUNIX_SCHED_BENCHMARK=$(SCHED_BENCHMARK)
CPPFLAGS += -DTUNIX_MONITOR_IDLE=$(MONITOR_IDLE)
CPPFLAGS += -DTUNIX_FORCE_FXSAVE=$(FORCE_FXSAVE) -DTUNIX_FORCE_XSAVE=$(FORCE_XSAVE) -DTUNIX_FORCE_XSAVEC=$(FORCE_XSAVEC) -DTUNIX_FORCE_MSR_TLS=$(FORCE_MSR_TLS)
ifeq ($(FORCE_XAPIC),1)
CPPFLAGS += -DTUNIX_FORCE_XAPIC
endif
ifeq ($(FORCE_REFERENCE_CLOCK),1)
CPPFLAGS += -DTUNIX_FORCE_REFERENCE_CLOCK
endif
ifeq ($(FORCE_COUNTDOWN),1)
CPPFLAGS += -DTUNIX_FORCE_COUNTDOWN
endif
ifneq ($(MM_FAULT_TEST),)
CPPFLAGS += -DTUNIX_MM_FAULT_TEST=$(MM_FAULT_TEST)
endif
ifneq ($(INTERRUPT_FAULT_TEST),)
CPPFLAGS += -DTUNIX_INTERRUPT_FAULT_TEST=$(INTERRUPT_FAULT_TEST)
endif

ifneq ($(CET_FAULT_TEST),)
ifeq ($(filter $(CET_FAULT_TEST),1 2 3 4),)
$(error CET_FAULT_TEST must be 1 (return), 2 (store), 3 (alias), or 4 (guard))
endif
CPPFLAGS += -DTUNIX_CET_FAULT_TEST=$(CET_FAULT_TEST)
endif

# Compiler tuning does not grant optional instructions. Only the admitted
# scalar ISA is enabled globally; individual hardware helpers gate other use.
KERNEL_TUNE ?= generic
MODERN_GPR_FLAGS := -mbmi -mbmi2 -mpopcnt -mlzcnt -madx -mmovbe
COMMON_FLAGS := -m64 -mcmodel=kernel -march=x86-64 -mtune=$(KERNEL_TUNE) -mno-red-zone -ffreestanding -fno-pie -fno-pic \
  -fno-stack-protector -msse2 -mfpmath=sse
CXXFLAGS += $(COMMON_FLAGS) -std=c++20 -O2 -g -Wall -Wextra -Werror \
  -ffunction-sections -fdata-sections -fno-exceptions -fno-rtti -fno-threadsafe-statics -fno-use-cxa-atexit
ASFLAGS += $(COMMON_FLAGS) -g

KERNEL_ELF := $(BUILD_DIR)/kernel/tunix.elf
DISK_IMAGE := $(BUILD_DIR)/images/tunix.img

ifeq ($(PCI_BOOT_ALLOCATE),1)
ifneq ($(ACPI_HARDWARE),1)
$(error PCI_BOOT_ALLOCATE requires ACPI_HARDWARE=1)
endif
endif

ifeq ($(NVME_BOOT),1)
ifneq ($(IOMMU_BOOT)$(ACPI_HARDWARE)$(IOMMU_LAB),110)
$(error NVME_BOOT requires IOMMU_BOOT=1 ACPI_HARDWARE=1 IOMMU_LAB=0)
endif
endif
ifneq ($(filter 1,$(NVME_TEST) $(NVME_READ_TEST) $(NVME_PERSIST_TEST)),)
ifneq ($(NVME_BOOT),1)
$(error NVME_TEST requires NVME_BOOT=1)
endif
ifeq ($(NVME_PERSIST_TEST),1)
ifneq ($(NVME_TEST)$(NVME_READ_TEST)$(EXT2_TEST)$(FAT32_TEST),0000)
$(error NVME_PERSIST_TEST requires its own isolated mount profile)
endif
ifeq ($(strip $(NVME_PERSIST_PARTUUID)),)
$(error NVME_PERSIST_PARTUUID must specify the approved partition's raw GUID bytes as hex)
endif
ifeq ($(strip $(NVME_PERSIST_FSUUID)),)
$(error NVME_PERSIST_FSUUID must specify the approved filesystem UUID bytes as hex)
endif
endif
endif
ifeq ($(AHCI_BOOT),1)
ifneq ($(IOMMU_BOOT)$(ACPI_HARDWARE)$(IOMMU_LAB),110)
$(error AHCI_BOOT requires IOMMU_BOOT=1 ACPI_HARDWARE=1 IOMMU_LAB=0)
endif
endif
ifeq ($(AHCI_TEST),1)
ifneq ($(AHCI_BOOT),1)
$(error AHCI_TEST requires AHCI_BOOT=1)
endif
endif

# Physical preflight uses ordinary discovery and admission, but no test fixtures,
# disk root, BAR allocation, shell or service workloads. Share this list with
# the convenience target so a recursive build cannot inherit a lab by accident.
DIAGNOSTIC_DISABLED_OPTIONS := COMPAT_TEST ROOT_DISK ROOT_BOOT_TEST AHCI_BOOT AHCI_TEST NVME_BOOT NVME_TEST NVME_READ_TEST NVME_PERSIST_TEST \
  FAT32_TEST FAT32_WRITE_TEST EXT2_TEST EXT2_WRITE_TEST DISK_EXEC_TEST PRIV_EXEC_TEST \
  PCI_RESOURCES PCI_BOOT_ALLOCATE PCI_INTX_TEST IOMMU_LAB IOMMU_INTERRUPT_LAB \
  IOMMU_USER_LAB IOMMU_QUEUE_TEST IOMMU_RETIRE_TEST IOMMU_FAULT_OVERFLOW \
  NIC_LAB NIC_BOOT_TEST NIC_MULTI_TEST ACPI_RUNTIME_TEST ACPI_STORM_TEST BUSYBOX BASH \
  SELF_TESTS SCHED_DEBUG PERF_TESTS SERVICE_DEMO SERVICE_BENCHMARK IPC_BENCHMARK \
  SCHED_BENCHMARK SCHED_EXTENDED
ifeq ($(filter $(DIAGNOSTIC_BOOT),0 1),)
$(error DIAGNOSTIC_BOOT must be 0 or 1)
endif
ifeq ($(DIAGNOSTIC_BOOT),1)
ifneq ($(filter 1,$(foreach option,$(DIAGNOSTIC_DISABLED_OPTIONS),$($(option)))),)
$(error DIAGNOSTIC_BOOT excludes test/lab/storage/shell profiles; use make diagnostic-uefi)
endif
ifneq ($(TASK_SCALE_COUNT),0)
$(error DIAGNOSTIC_BOOT excludes task scaling)
endif
ifneq ($(strip $(MM_FAULT_TEST) $(INTERRUPT_FAULT_TEST) $(CET_FAULT_TEST)),)
$(error DIAGNOSTIC_BOOT excludes fault injection)
endif
ifneq ($(ACPI_NAMESPACE)$(ACPI_RUNTIME)$(ACPI_HARDWARE)$(IOMMU_BOOT),1111)
$(error DIAGNOSTIC_BOOT requires full ACPI and normal IOMMU admission)
endif
ifneq ($(PCI_DISCOVERY),auto)
$(error DIAGNOSTIC_BOOT requires PCI_DISCOVERY=auto)
endif
endif

ifeq ($(N100_HANDOFF),1)
ifeq ($(filter diagnostic-uefi test-diagnostic-uefi,$(MAKECMDGOALS))$(filter 1,$(DIAGNOSTIC_BOOT) $(USB_BOOT)),)
$(error N100_HANDOFF requires the isolated diagnostic or explicit USB runtime build)
endif
endif

ifeq ($(USB_START_TEST),1)
ifneq ($(IOMMU_BOOT)$(ACPI_HARDWARE)$(IOMMU_LAB)$(NIC_LAB),1100)
$(error USB_START_TEST requires normal IOMMU/ACPI handoff and excludes device laboratories)
endif
endif

ifeq ($(USB_BOOT),1)
ifneq ($(IOMMU_BOOT)$(ACPI_HARDWARE)$(IOMMU_LAB)$(NIC_LAB),1100)
$(error USB_BOOT requires normal IOMMU/ACPI handoff and excludes device laboratories)
endif
endif

ifeq ($(USB_RUNTIME_TEST),1)
ifneq ($(USB_BOOT),1)
$(error USB_RUNTIME_TEST requires USB_BOOT=1)
endif
endif

# Independent service-backed descriptor fixture; never started by demo.
STREAM_TEST ?= 0
