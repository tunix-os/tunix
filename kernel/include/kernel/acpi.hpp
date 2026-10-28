#pragma once
#include <kernel/memory.hpp>
#include <kernel/io_firmware.hpp>

namespace kernel::acpi {
struct Gsi {
    uint32_t value;
};

struct Processor {
    uint32_t uid, apic_id;
    bool enabled, online_capable;
};

struct IoApic {
    uint64_t address;
    Gsi base;
    uint8_t id;
};

struct Override {
    Gsi gsi;
    uint16_t flags;
    uint8_t source;
};

struct Nmi {
    uint32_t uid;
    Gsi gsi;
    uint16_t flags;
    uint8_t lint;
    bool local, all_processors;
};

// Generic Address Structure values identify memory or I/O register access.
// The parser validates width/offset/access before consumers map or read them.
struct Gas {
    uint64_t address;
    uint8_t space, width, offset, access;
};

struct Hpet {
    Gas registers;
    uint32_t block_id;
    uint16_t minimum_tick;
    uint8_t number, page_protection;
};

// Explicit boot resource limits; overflow fails discovery, never truncates a
// topology. IDs are firmware values, not array indices. No firmware pointers.
struct Platform {
    static constexpr size_t max_processors = 256, max_io_apics = 32;
    static constexpr size_t max_nmis = 64, max_hpets = 8;
    IoFirmware io;
    uint8_t rsdp_revision;
    char oem_id[7], oem_table_id[9]; // Printable, terminated IDs from validated root table.
    Processor processors[max_processors];
    IoApic io_apics[max_io_apics];
    Override overrides[16];
    Nmi nmis[max_nmis];
    Hpet hpets[max_hpets];
    size_t processor_count, io_apic_count, override_count, nmi_count, hpet_count;
    uint64_t local_apic_address;
    uint64_t facs_address; // Preferred FADT pointer; not a copied synchronization object.
    Gas pm_timer;
    uint32_t fadt_flags;
    uint16_t boot_architecture;
    uint8_t rtc_century;
    bool legacy_pic, has_fadt, pm_timer_32bit, used_xsdt;
};

// Reader must copy stable firmware bytes and reject inaccessible ranges. The
// parser makes bounded reads (<=256 bytes), checks overflow before every call,
// and never dereferences a firmware-provided address itself.
struct Reader {
    void* context;
    bool (*copy)(void*, uint64_t, void*, size_t);
};
enum class Error {
    none,
    no_rsdp,
    malformed,
    checksum,
    inaccessible,
    limit,
    duplicate,
    missing_madt
};
Error discover(memory::ByteView rsdp, Reader reader, Platform& output);
const char* error_string(Error error);
bool initialize();
const Platform& platform(); // Published only after successful initialize().
}
