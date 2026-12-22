// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <tunix/hardware_info.h>
#include <stdio.h>
#include <string.h>
#include <errno.h>
#include <stdlib.h>

// libc's fault-contained startup probe result, local to this process. This
// reports successful execution, not timing or monitored-store qualification.
extern "C" uint64_t tunix_sync_usable_waits(void);

namespace {
const char* state(unsigned value) {
    return value == TU_HARDWARE_COMPLETE  ? "complete"
           : value == TU_HARDWARE_PARTIAL ? "partial"
                                          : "unavailable";
}

// Firmware/CPUID strings are observable input, including on virtual platforms.
void clean(char* text) {
    for (; *text; ++text)
        if (*text < 32 || *text > 126 || *text == '"' || *text == '\\')
            *text = '?';
}

void cpu_record(tunix_cpu_record r, const tunix_cpu_detail& d, bool json) {
    r.vendor[sizeof(r.vendor) - 1] = 0;
    clean(r.vendor);
    char brand[49]{};
    memcpy(brand, d.brand, 48);
    clean(brand);
    if (json) {
        printf("{\"cpu\":%u,\"apic\":%u,\"vendor\":\"%s\",\"signature\":%u,\"valid\":%u,"
               "\"core\":%u,\"package\":%u,\"llc_bytes\":%llu,\"siblings\":%llu,"
               "\"llc_cpus\":%llu,\"advertised\":%llu,\"enabled\":%llu,"
               "\"brand\":\"%s\",\"detail_valid\":%u,\"features\":%llu,"
               "\"xstate_enabled\":%llu,\"common_tsc_hz\":%llu,\"process_usable_waits\":%llu}",
               r.cpu, r.apic, r.vendor, r.signature, r.valid, r.core, r.package,
               (unsigned long long)r.llc_bytes, (unsigned long long)r.siblings,
               (unsigned long long)r.llc_cpus, (unsigned long long)r.advertised,
               (unsigned long long)r.enabled, brand, d.valid, (unsigned long long)d.advertised,
               (unsigned long long)d.xstate_enabled, (unsigned long long)d.common_tsc_hz,
               (unsigned long long)tunix_sync_usable_waits());
        return;
    }
    char core[24] = "?", package[24] = "?", cache[24] = "?";
    if (r.valid & TU_CPU_CORE_KNOWN)
        snprintf(core, sizeof(core), "%u", r.core);
    if (r.valid & TU_CPU_PACKAGE_KNOWN)
        snprintf(package, sizeof(package), "%u", r.package);
    if (r.valid & TU_CPU_CACHE_KNOWN)
        snprintf(cache, sizeof(cache), "%llu", (unsigned long long)(r.llc_bytes / 1024));
    printf("%3u %4u %-13s %08x %4s %7s %7s %11u %10u\n", r.cpu, r.apic, r.vendor, r.signature, core,
           package, cache, unsigned(bool(r.enabled & TU_ENABLED_PCID)),
           unsigned(bool(r.enabled & TU_ENABLED_CET)));
    printf("    advertised: PCID=%u INVPCID=%u WAITPKG=%u MWAITX=%u CLFLUSHOPT=%u PREFETCHW=%u\n",
           unsigned(bool(r.advertised & TU_HW_PCID)), unsigned(bool(r.advertised & TU_HW_INVPCID)),
           unsigned(bool(r.advertised & TU_HW_WAITPKG)),
           unsigned(bool(r.advertised & TU_HW_MWAITX)),
           unsigned(bool(r.advertised & TU_HW_CLFLUSHOPT)),
           unsigned(bool(r.advertised & TU_HW_PREFETCHW)));
    printf("    model: %s\n    advertised extensions:", d.valid & TU_CPU_BRAND_KNOWN ? brand : "?");
    constexpr const char* names[]{"AVX",  "AVX2",     "AVX512F", "BMI1",  "BMI2",
                                  "ADX",  "FSGSBASE", "PKU",     "SHSTK", "RDPID",
                                  "ERMS", "FSRM",     "XSAVEC",  "AES",   "SHA"};
    for (unsigned bit = 0; bit < sizeof(names) / sizeof(names[0]); ++bit)
        if (d.advertised & (1ull << bit))
            printf(" %s", names[bit]);
    printf("\n    saved-xstate=%llx common-TSC-Hz=%llu process-usable-waits=%llu\n",
           (unsigned long long)d.xstate_enabled, (unsigned long long)d.common_tsc_hz,
           (unsigned long long)tunix_sync_usable_waits());
}

const char* filesystem_name(unsigned type) {
    return type == TU_FS_EXT4    ? "ext4"
           : type == TU_FS_EXT2  ? "ext2"
           : type == TU_FS_FAT32 ? "fat32"
                                 : "?";
}

void block_record(const tunix_block_record& r, tunix_block_detail detail,
                  const tunix_block_media& media, const tunix_partition_record* parts,
                  unsigned count, bool json) {
    detail.model[sizeof(detail.model) - 1] = 0;
    detail.serial[sizeof(detail.serial) - 1] = 0;
    clean(detail.model);
    clean(detail.serial);
    const char* transport = detail.transport == TU_DISK_AHCI   ? "ahci"
                            : detail.transport == TU_DISK_NVME ? "nvme"
                            : detail.transport == TU_DISK_USB  ? "usb"
                                                               : "unknown";
    if (json) {
        printf("{\"transport\":\"%s\",\"unit\":%u,\"model\":\"%s\",\"serial\":\"%s\","
               "\"pci_valid\":%s,\"segment\":%u,\"bus\":%u,\"slot\":%u,\"function\":%u,",
               transport, detail.unit, detail.model, detail.serial,
               detail.flags & TU_BLOCK_PCI_VALID ? "true" : "false", detail.segment, detail.bus,
               detail.slot, detail.function);
        printf("\"identity\":%llu,\"name\":\"disk%llu\",\"sectors\":%llu,"
               "\"sector_bytes\":%u,\"max_sectors\":%u,\"flags\":%u,"
               "\"partitions_known\":%s,\"media_flags\":%u,\"partitions\":[",
               (unsigned long long)r.identity, (unsigned long long)(r.identity - 1),
               (unsigned long long)r.sectors, r.sector_bytes, r.max_sectors, r.flags,
               media.flags & TU_MEDIA_CATALOG_KNOWN ? "true" : "false", media.flags);
    } else {
        printf("disk%-5llu %10llu %12u %8u %5u\n", (unsigned long long)(r.identity - 1),
               (unsigned long long)r.sectors, r.sector_bytes,
               unsigned(bool(r.flags & TU_BLOCK_WRITABLE)),
               unsigned(bool(r.flags & TU_BLOCK_FLUSH)));
        printf("    transport=%s unit=%u model=%s serial=%s", transport, detail.unit, detail.model,
               detail.serial);
        if (media.flags & TU_MEDIA_OFFLINE)
            fputs(" offline", stdout);
        if (detail.flags & TU_BLOCK_PCI_VALID)
            printf(" pci=%04x:%02x:%02x.%u", detail.segment, detail.bus, detail.slot,
                   detail.function);
        putchar('\n');
        if (!(media.flags & TU_MEDIA_CATALOG_KNOWN))
            puts("    partition catalog: unknown");
    }
    bool first = true;
    for (unsigned i = 0; i < count; ++i) {
        const auto& p = parts[i];
        if (json) {
            if (!first)
                putchar(',');
            printf("{\"identity\":%llu,\"number\":%u,\"first\":%llu,\"sectors\":%llu,"
                   "\"sector_bytes\":%u,\"format\":%u,\"flags\":%u,\"filesystem\":%u,"
                   "\"mount_device\":%llu}",
                   (unsigned long long)p.identity, p.number, (unsigned long long)p.first,
                   (unsigned long long)p.sectors, p.sector_bytes, p.format, p.flags, p.filesystem,
                   (unsigned long long)p.mount_device);
        } else
            printf("  disk%llup%u sectors=%llu first=%llu fs=%s mount=%s device=%llu%s\n",
                   (unsigned long long)(r.identity - 1), p.number, (unsigned long long)p.sectors,
                   (unsigned long long)p.first, filesystem_name(p.filesystem),
                   p.flags & TU_PART_BOOT_ROOT ? "/"
                   : p.flags & TU_PART_MOUNTED ? "attached"
                                               : "-",
                   (unsigned long long)p.mount_device, p.flags & TU_PART_FAILED ? " failed" : "");
        first = false;
    }
    if (json)
        fputs("]}", stdout);
}

template <typename Record> struct Snapshot {
    Record* records{};
    unsigned count{};

    ~Snapshot() {
        free(records);
    }

    bool read(unsigned kind, uint64_t& generation, unsigned& status) {
        struct tunix_hardware_query q{};
        q.version = TU_HARDWARE_VERSION;
        q.bytes = sizeof(q);
        q.kind = kind;
        q.generation = generation;
        count = 0;
        unsigned total = 0;
        bool first = true;
        do {
            if (tunix_hardware_query(&q))
                return false;
            if (first) {
                total = q.total;
                if (total > SIZE_MAX / sizeof(Record)) {
                    errno = EOVERFLOW;
                    return false;
                }
                if (total) {
                    auto* storage =
                        static_cast<Record*>(realloc(records, size_t(total) * sizeof(Record)));
                    if (!storage)
                        return false;
                    records = storage;
                }
                first = false;
            }
            if (q.total != total || q.count > TU_HARDWARE_BATCH || q.count > total - count) {
                errno = EIO;
                return false;
            }
            if (q.count)
                memcpy(records + count, &q.records, q.count * sizeof(Record));
            count += q.count;
            status = q.status;
        } while (q.count);
        if (count != total) {
            errno = EIO;
            return false;
        }
        generation = q.generation;
        return true;
    }
};

int block_main(bool json) {
    Snapshot<tunix_block_record> disks;
    Snapshot<tunix_block_detail> details;
    Snapshot<tunix_block_media> media;
    Snapshot<tunix_partition_record> parts;
    unsigned status = TU_HARDWARE_UNAVAILABLE;
    bool complete = false;
    for (unsigned retry = 0; retry < 4 && !complete; ++retry) {
        uint64_t inventory = 0, metadata = 0;
        if (!disks.read(TU_HARDWARE_BLOCK, inventory, status) ||
            !details.read(TU_HARDWARE_BLOCK_DETAIL, inventory, status) ||
            !media.read(TU_HARDWARE_BLOCK_MEDIA, metadata, status) ||
            !parts.read(TU_HARDWARE_PARTITION, metadata, status)) {
            if (errno == EAGAIN)
                continue;
            perror("block inventory");
            return 1;
        }
        complete = disks.count == details.count && disks.count == media.count;
        unsigned cursor = 0;
        for (unsigned i = 0; complete && i < disks.count; ++i) {
            const auto& disk = disks.records[i];
            const auto& medium = media.records[i];
            complete = disk.identity == details.records[i].identity &&
                       disk.identity == medium.identity &&
                       medium.partitions <= parts.count - cursor;
            for (unsigned j = 0; complete && j < medium.partitions; ++j)
                complete = parts.records[cursor++].disk == disk.identity;
        }
        complete = complete && cursor == parts.count;
    }
    if (!complete) {
        fputs("block metadata changed repeatedly; try again\n", stderr);
        return 1;
    }
    if (json)
        printf("{\"version\":1,\"status\":\"%s\",\"total\":%u,\"records\":[", state(status),
               disks.count);
    else {
        printf("BLOCK: %s, %u records\n", state(status), disks.count);
        puts("NAME       SECTORS SECTOR-BYTES WRITABLE FLUSH");
    }
    unsigned cursor = 0;
    for (unsigned i = 0; i < disks.count; ++i) {
        if (json && i)
            putchar(',');
        const auto& medium = media.records[i];
        block_record(disks.records[i], details.records[i], medium,
                     medium.partitions ? parts.records + cursor : nullptr, medium.partitions, json);
        cursor += medium.partitions;
    }
    if (json)
        puts("]}");
    return fflush(stdout) || ferror(stdout) || status != TU_HARDWARE_COMPLETE ? 1 : 0;
}

}

namespace {
int usb_main(bool json) {
    Snapshot<tunix_usb_record> devices;
    unsigned status = TU_HARDWARE_UNAVAILABLE;
    bool complete = false;
    for (unsigned retry = 0; retry < 4 && !complete; ++retry) {
        uint64_t generation = 0;
        complete = devices.read(TU_HARDWARE_USB, generation, status);
        if (!complete && errno != EAGAIN) {
            perror("USB inventory");
            return 1;
        }
    }
    const auto count = devices.count;
    if (!complete) {
        fputs("USB inventory changed repeatedly; try again\n", stderr);
        return 1;
    }
    if (json)
        printf("{\"version\":1,\"scope\":\"managed-xhci\",\"status\":\"%s\","
               "\"total\":%u,\"records\":[",
               state(status), count);
    else {
        printf("USB: %s, %u records (managed USB2 transports)\n", state(status), count);
        puts("ID  CONTROLLER PORT ROUTE SLOT VENDOR:PRODUCT SPEED-Kbps STATE");
    }
    for (unsigned i = 0; i < count; ++i) {
        const auto& r = devices.records[i];
        if (json) {
            if (i)
                putchar(',');
            printf("{\"identity\":%llu,\"controller\":%u,\"root_port\":%u,\"route\":%u,"
                   "\"slot\":%u,\"depth\":%u,\"vendor\":%u,\"product\":%u,"
                   "\"revision\":%u,\"usb_version\":%u,\"device_class\":%u,"
                   "\"subclass\":%u,\"protocol\":%u,\"configurations\":%u,"
                   "\"speed_kbps\":%u,\"flags\":%u}",
                   (unsigned long long)r.identity, r.controller, r.root_port, r.route, r.slot,
                   r.depth, r.vendor, r.product, r.revision, r.usb_version, r.device_class,
                   r.subclass, r.protocol, r.configurations, r.speed_kbps, r.flags);
        } else
            printf("%3llu %10u %4u %05x %4u %04x:%04x %10u %s%s\n", (unsigned long long)r.identity,
                   r.controller, r.root_port, r.route, r.slot, r.vendor, r.product, r.speed_kbps,
                   r.flags & TU_USB_RETAINED ? "retained"
                   : r.flags & TU_USB_READY  ? "ready"
                                             : "descriptor",
                   r.flags & TU_USB_HUB ? " hub" : "");
    }
    if (json)
        puts("]}");
    return fflush(stdout) || ferror(stdout) || status != TU_HARDWARE_COMPLETE ? 1 : 0;
}
}

int pci_main(int argc, char** argv);

int hardware_main(int argc, char** argv, unsigned kind) {
    if (kind == TU_HARDWARE_PCI)
        return pci_main(argc, argv);
    const bool block = kind == TU_HARDWARE_BLOCK;
    const char* name = block ? "lsblk" : kind == TU_HARDWARE_USB ? "lsusb" : "lscpu";
    bool json = false;
    if (argc == 2 && !strcmp(argv[1], "--json"))
        json = true;
    else if (argc != 1) {
        fprintf(stderr, "usage: %s [--json]\n", name);
        return 2;
    }
    if (kind == TU_HARDWARE_USB)
        return usb_main(json);
    if (block)
        return block_main(json);
    struct tunix_hardware_query q{};
    q.version = TU_HARDWARE_VERSION;
    q.bytes = sizeof(q);
    q.kind = kind;
    bool first = true, header = false;
    unsigned discovery = TU_HARDWARE_UNAVAILABLE;
    do {
        struct tunix_hardware_query detail{};
        detail.version = TU_HARDWARE_VERSION;
        detail.bytes = sizeof(detail);
        detail.kind = TU_HARDWARE_CPU_DETAIL;
        detail.generation = q.generation;
        detail.cursor = q.cursor;
        if (tunix_hardware_query(&q)) {
            perror("hardware query");
            return 1;
        }
        if (tunix_hardware_query(&detail) || detail.count != q.count || detail.cursor != q.cursor ||
            detail.total != q.total) {
            fputs("hardware detail query failed or disagreed with inventory\n", stderr);
            return 1;
        }
        if (!header) {
            discovery = q.status;
            if (json)
                printf("{\"version\":1,\"status\":\"%s\",\"total\":%u,\"records\":[",
                       state(q.status), q.total);
            else {
                printf("CPU: %s, %u records\n", state(q.status), q.total);
                puts(
                    "CPU APIC VENDOR        SIGNATURE CORE PACKAGE LLC-KiB PCID-active CET-active");
            }
            header = true;
        }
        for (unsigned i = 0; i < q.count; ++i) {
            if (json && !first)
                putchar(',');
            first = false;
            cpu_record(q.records.cpus[i], detail.records.cpu_details[i], json);
        }
    } while (q.count);
    if (json)
        puts("]}");
    return fflush(stdout) || ferror(stdout) || discovery != TU_HARDWARE_COMPLETE ? 1 : 0;
}
