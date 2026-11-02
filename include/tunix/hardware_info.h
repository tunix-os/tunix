#pragma once
#include <stdint.h>

#define TU_HARDWARE_VERSION 1
#define TU_HARDWARE_BATCH 8

enum { TU_HARDWARE_CPU = 1, TU_HARDWARE_PCI = 2 };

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
    } records;
};
#ifdef __cplusplus
extern "C" {
#endif
int tunix_hardware_query(struct tunix_hardware_query*);
#ifdef __cplusplus
}
#endif
