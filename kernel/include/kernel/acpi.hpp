// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/memory.hpp>
#include <kernel/io_firmware.hpp>
#include <kernel/heap.hpp>
#include <new>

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

// Published ACPI records are immutable after discovery. Growth is confined
// to the parser, before any AP or device driver can retain a record address.
template <class T> class FirmwareRecords {
    T* data_ = nullptr;
    size_t capacity_ = 0;

public:
    FirmwareRecords() = default;
    FirmwareRecords(const FirmwareRecords&) = delete;
    FirmwareRecords& operator=(const FirmwareRecords&) = delete;

    ~FirmwareRecords() {
        reset();
    }

    void reset() {
        memory::deallocate(data_);
        data_ = nullptr;
        capacity_ = 0;
    }

    bool append(size_t& count, T value) {
        if (count == capacity_) {
            if (capacity_ > SIZE_MAX / sizeof(T) / 2)
                return false;
            const auto next = capacity_ ? capacity_ * 2 : 1;
            auto* records = static_cast<T*>(memory::allocate(next * sizeof(T), alignof(T)));
            if (!records)
                return false;
            for (size_t i = 0; i < count; ++i)
                new (records + i) T(data_[i]);
            memory::deallocate(data_);
            data_ = records;
            capacity_ = next;
        }
        new (data_ + count++) T(value);
        return true;
    }

    const T& operator[](size_t index) const {
        return data_[index];
    }
};

struct PlatformData {
    uint8_t rsdp_revision;
    char oem_id[7], oem_table_id[9]; // Printable, terminated IDs from validated root table.
    size_t processor_count, io_apic_count, override_count, nmi_count, hpet_count;
    uint64_t local_apic_address;
    uint64_t facs_address; // Preferred FADT pointer; not a copied synchronization object.
    Gas pm_timer;
    uint32_t fadt_flags;
    uint16_t boot_architecture, sci_interrupt;
    uint8_t rtc_century;
    bool legacy_pic, has_fadt, pm_timer_32bit, used_xsdt;
};

struct Platform : PlatformData {
    IoFirmware io;
    FirmwareRecords<Processor> processors;
    FirmwareRecords<IoApic> io_apics;
    FirmwareRecords<Override> overrides;
    FirmwareRecords<Nmi> nmis;
    FirmwareRecords<Hpet> hpets;

    /// Translate legacy ISA sources and the FADT SCI. Other inputs are GSIs.
    const Override* interrupt_override(uint32_t source) const {
        if (source >= 16 && (!has_fadt || source != sci_interrupt))
            return nullptr;
        for (size_t i = 0; i < override_count; ++i)
            if (overrides[i].source == source)
                return &overrides[i];
        return nullptr;
    }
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
