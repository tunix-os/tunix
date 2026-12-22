// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

// Use the actual command implementation with deterministic multi-page providers.
#include "../userspace/tools/hardware.cpp"
#include <cassert>
#include <cstdlib>

extern "C" uint64_t tunix_sync_usable_waits() {
    return 0;
}

extern "C" int tunix_hardware_query(struct tunix_hardware_query* q) {
    assert(q->version == 1 && q->bytes == sizeof(*q));
    const char* mode = getenv("HW_TEST_MODE");
    static bool changed = false;
    if (mode && !strcmp(mode, "fail")) {
        errno = EPERM;
        return -1;
    }
    if (mode && q->kind == TU_HARDWARE_USB && q->cursor &&
        ((!strcmp(mode, "retry") && !changed) || !strcmp(mode, "churn"))) {
        changed = true;
        errno = EAGAIN;
        return -1;
    }
    if (mode && q->kind == TU_HARDWARE_PARTITION && !q->cursor &&
        ((!strcmp(mode, "retry") && !changed) || !strcmp(mode, "churn"))) {
        changed = true;
        errno = EAGAIN;
        return -1;
    }
    q->generation = 1;
    q->status = TU_HARDWARE_COMPLETE;
    if (mode && !strcmp(mode, "partial"))
        q->status = TU_HARDWARE_PARTIAL;
    q->total = 2;
    if (mode && !strcmp(mode, "large"))
        q->total = q->kind == TU_HARDWARE_PARTITION ? 2050 : 65;
    assert(q->cursor <= q->total);
    q->count = q->cursor < q->total ? 1 : 0;
    if (mode && !strcmp(mode, "unknown") && q->kind == TU_HARDWARE_PARTITION) {
        q->count = q->total = 0;
        return 0;
    }
    if (!q->count)
        return 0;
    const unsigned id = q->cursor++;
    memset(&q->records, 0, sizeof(q->records));
    if (q->kind == TU_HARDWARE_CPU) {
        auto& r = q->records.cpus[0];
        r.cpu = id;
        r.apic = id * 2;
        r.siblings = 1ull << id;
        r.llc_cpus = 3;
        strcpy(r.vendor, "bad\"\\\n");
        r.enabled = TU_ENABLED_CET;
    } else if (q->kind == TU_HARDWARE_CPU_DETAIL) {
        auto& r = q->records.cpu_details[0];
        r.cpu = id;
        memset(r.brand, 'x', sizeof(r.brand)); // Deliberately no NUL.
        r.brand[3] = '\n';
        r.valid = TU_CPU_BRAND_KNOWN;
        r.advertised = TU_DETAIL_AVX512F | TU_DETAIL_BMI2;
        r.xstate_enabled = 0x2e7;
    } else if (q->kind == TU_HARDWARE_PCI_DETAIL) {
        q->records.pci_details[0] = {id + 1, TU_PCI_PCIE | TU_PCI_MSI, TU_PCI_ACS};
    } else if (q->kind == TU_HARDWARE_BLOCK) {
        q->records.blocks[0] = {id + 1, 10000, 512, 128, TU_BLOCK_WRITABLE | TU_BLOCK_FLUSH, 0};
    } else if (q->kind == TU_HARDWARE_BLOCK_DETAIL) {
        auto& r = q->records.block_details[0];
        r.identity = id + 1;
        r.transport = TU_DISK_NVME;
        r.unit = 7;
        memset(r.model, 'M', sizeof(r.model));
        strcpy(r.serial, "bad\"\\\n");
    } else if (q->kind == TU_HARDWARE_BLOCK_MEDIA) {
        q->records.media[0] = {id + 1, id + 20, 1, TU_MEDIA_CATALOG_KNOWN | TU_MEDIA_WRITE_OWNER};
        if (mode && !strcmp(mode, "large"))
            q->records.media[0].partitions = id == 64 ? 2 : 32;
        if (mode && !strcmp(mode, "unknown"))
            q->records.media[0] = {id + 1, 0, 0, 0};
    } else if (q->kind == TU_HARDWARE_PARTITION) {
        q->records.partitions[0] = {
            id + 100,   id + 1,      2048,
            4096,       id + 20,     1,
            512,        TU_PART_MBR, TU_PART_SELECTED | TU_PART_MOUNTED | TU_PART_BOOT_ROOT,
            TU_FS_EXT2, 0,           id + 300};
        if (mode && !strcmp(mode, "large")) {
            q->records.partitions[0].disk = id / 32 + 1;
            q->records.partitions[0].number = id % 32 + 1;
        }
    } else if (q->kind == TU_HARDWARE_USB) {
        auto& r = q->records.usb[0];
        r.identity = id + 1;
        r.vendor = 0x1234;
        r.product = 0x5678;
        r.root_port = 2;
        r.slot = id + 1;
        r.speed_kbps = 1500;
        r.flags = TU_USB_DESCRIPTOR | TU_USB_READY;
    } else {
        auto& r = q->records.pci[0];
        r.identity = id + 1;
        r.segment = id;
        r.bus = 4;
        r.slot = 5;
        r.function = 1;
        r.vendor = 0x1234;
        r.device = 0xabcd;
        r.class_revision = 0x01060102;
    }
    return 0;
}

int main(int argc, char** argv) {
    // Temporary directory names may contain "cpu", "blk" or "usb". Select the
    // executable basename, not an accidental substring of its parent path.
    const char* name = strrchr(argv[0], '/');
    name = name ? name + 1 : argv[0];
    return hardware_main(argc, argv,
                         !strcmp(name, "lscpu")   ? TU_HARDWARE_CPU
                         : !strcmp(name, "lsblk") ? TU_HARDWARE_BLOCK
                         : !strcmp(name, "lsusb") ? TU_HARDWARE_USB
                                                  : TU_HARDWARE_PCI);
}
