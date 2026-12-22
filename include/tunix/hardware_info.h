// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stdint.h>

#define TU_HARDWARE_VERSION 1
#define TU_HARDWARE_BATCH 8

enum {
    TU_HARDWARE_CPU = 1,
    TU_HARDWARE_PCI = 2,
    TU_HARDWARE_CPU_DETAIL = 3,
    TU_HARDWARE_PCI_DETAIL = 4,
    TU_HARDWARE_BLOCK = 5,
    TU_HARDWARE_USB = 6,
    TU_HARDWARE_BLOCK_MEDIA = 7,
    TU_HARDWARE_PARTITION = 8,
    TU_HARDWARE_BLOCK_DETAIL = 9
};

enum { TU_HARDWARE_COMPLETE = 1, TU_HARDWARE_PARTIAL = 2, TU_HARDWARE_UNAVAILABLE = 3 };

enum { TU_CPU_CORE_KNOWN = 1, TU_CPU_PACKAGE_KNOWN = 2, TU_CPU_CACHE_KNOWN = 4 };

// These feature bits mean advertised hardware support, not enabled instructions.
enum {
    TU_HW_PCID = 1,
    TU_HW_INVPCID = 2,
    TU_HW_WAITPKG = 4,
    TU_HW_MWAITX = 8,
    TU_HW_CLFLUSHOPT = 16,
    TU_HW_PREFETCHW = 32
};

enum { TU_ENABLED_PCID = 1, TU_ENABLED_CET = 2 };

struct tunix_cpu_record {
    uint32_t cpu, apic, signature, valid;
    uint32_t core, package, llc_level, reserved;
    uint64_t siblings, llc_cpus, llc_bytes, advertised, enabled;
    char vendor[16];
};

struct tunix_pci_record {
    uint64_t identity; // Boot-local observation ID; never a grant token.
    uint32_t class_revision, flags;
    uint16_t segment, vendor, device, parent_segment;
    uint8_t bus, slot, function, parent_bus, parent_slot, parent_function;
    uint16_t reserved;
};

enum { TU_PCI_PARENT_VALID = 1, TU_PCI_DIAGNOSTIC_ONLY = 2 };

// Additive detail kinds preserve the original CPU/PCI strides and request size.
// Brand bytes are fixed-width CPUID text, not necessarily NUL terminated.
struct tunix_cpu_detail {
    uint32_t cpu, valid;
    char brand[48];
    uint64_t advertised, xstate_enabled, common_tsc_hz, reserved;
};

enum { TU_CPU_BRAND_KNOWN = 1, TU_CPU_COMMON_TSC = 2 };

enum {
    TU_DETAIL_AVX = 1,
    TU_DETAIL_AVX2 = 2,
    TU_DETAIL_AVX512F = 4,
    TU_DETAIL_BMI1 = 8,
    TU_DETAIL_BMI2 = 16,
    TU_DETAIL_ADX = 32,
    TU_DETAIL_FSGSBASE = 64,
    TU_DETAIL_PKU = 128,
    TU_DETAIL_SHSTK = 256,
    TU_DETAIL_RDPID = 512,
    TU_DETAIL_ERMS = 1024,
    TU_DETAIL_FSRM = 2048,
    TU_DETAIL_XSAVEC = 4096,
    TU_DETAIL_AES = 8192,
    TU_DETAIL_SHA = 16384
};

struct tunix_pci_detail {
    uint64_t identity;
    uint32_t capabilities, ambiguous;
};

// Presence means a unique, parsed capability, never active use or driver binding.
enum {
    TU_PCI_PM = 1,
    TU_PCI_MSI = 2,
    TU_PCI_MSIX = 4,
    TU_PCI_PCIE = 8,
    TU_PCI_ACS = 16,
    TU_PCI_ARI = 32,
    TU_PCI_ATS = 64,
    TU_PCI_PASID = 128,
    TU_PCI_PRI = 256,
    TU_PCI_SRIOV = 512
};

struct tunix_block_record {
    uint64_t identity, sectors;
    uint32_t sector_bytes, max_sectors, flags, reserved;
};

// Additive detail query; original record strides and query size stay unchanged.
// These fields describe attachment, never authority or persistent unique identity.
struct tunix_block_detail {
    uint64_t identity;
    uint32_t unit, flags;
    uint16_t segment;
    uint8_t bus, slot, function, transport, reserved[2];
    char model[41], serial[21];
};
enum { TU_BLOCK_PCI_VALID = 1 };
enum { TU_DISK_UNKNOWN = 0, TU_DISK_AHCI = 1, TU_DISK_NVME = 2, TU_DISK_USB = 3 };

enum { TU_BLOCK_WRITABLE = 1, TU_BLOCK_FLUSH = 2 };

// Descriptors copied by managed USB2 transports. No serial strings or handles.
struct tunix_usb_record {
    uint64_t identity;
    uint32_t controller, route, flags, speed_kbps;
    uint16_t vendor, product, revision, usb_version;
    uint8_t root_port, slot, depth, device_class, subclass, protocol, configurations, reserved;
};

enum { TU_USB_DESCRIPTOR = 1, TU_USB_READY = 2, TU_USB_HUB = 4, TU_USB_RETAINED = 8 };

// Mutable, owner-published metadata. An unknown catalog is not an empty disk.
struct tunix_block_media {
    uint64_t identity, lease;
    uint32_t partitions, flags;
};

enum { TU_MEDIA_CATALOG_KNOWN = 1, TU_MEDIA_WRITE_OWNER = 2, TU_MEDIA_FAILED = 4, TU_MEDIA_OFFLINE = 8 };

struct tunix_partition_record {
    uint64_t identity, disk, first, sectors, lease;
    uint32_t number, sector_bytes, format, flags;
    uint32_t filesystem, reserved;
    uint64_t mount_device;
};

enum { TU_PART_MBR = 1, TU_PART_GPT = 2 };

enum { TU_PART_SELECTED = 1, TU_PART_MOUNTED = 2, TU_PART_BOOT_ROOT = 4, TU_PART_FAILED = 8 };

enum { TU_FS_UNKNOWN = 0, TU_FS_EXT2 = 1, TU_FS_FAT32 = 2, TU_FS_EXT4 = 3 };

// Zero the entire request, set version/bytes/kind. generation=cursor=0 starts
// traversal. Reuse returned header for continuation; count=0 marks the end.
// PCI completeness is discovery-wide. No hardware access is triggered by reads.
struct tunix_hardware_query {
    uint32_t version, bytes, kind, status;
    uint64_t generation, cursor;
    uint32_t count, total;
    uint64_t reserved[2];

    union {
        struct tunix_cpu_record cpus[TU_HARDWARE_BATCH];
        struct tunix_pci_record pci[TU_HARDWARE_BATCH];
        struct tunix_cpu_detail cpu_details[TU_HARDWARE_BATCH];
        struct tunix_pci_detail pci_details[TU_HARDWARE_BATCH];
        struct tunix_block_record blocks[TU_HARDWARE_BATCH];
        struct tunix_block_detail block_details[TU_HARDWARE_BATCH];
        struct tunix_usb_record usb[TU_HARDWARE_BATCH];
        struct tunix_block_media media[TU_HARDWARE_BATCH];
        struct tunix_partition_record partitions[TU_HARDWARE_BATCH];
    } records;
};
#ifdef __cplusplus
static_assert(sizeof(tunix_block_detail) == 88);
static_assert(sizeof(tunix_cpu_record) == 88 && sizeof(tunix_cpu_detail) == 88);
static_assert(sizeof(tunix_pci_record) == 32 && sizeof(tunix_hardware_query) == 760);
extern "C" {
#endif
int tunix_hardware_query(struct tunix_hardware_query*);
#ifdef __cplusplus
}
#endif
