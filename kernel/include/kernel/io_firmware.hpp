// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/heap.hpp>
#include <stddef.h>
#include <stdint.h>

namespace kernel::acpi {
struct Reader;
enum class Error;
enum class IoKind { mcfg, dmar, ivrs };

struct Ecam {
    uint64_t base; // Bus-zero relative, including when first_bus != 0.
    uint16_t segment;
    uint8_t first_bus, last_bus;
};

// Immutable copied firmware, never MMIO. Record offsets refer to bytes[] and
// remain valid after copying the containing object. Structural validation is
// not requester scope resolution or proof that remapping is enabled.
struct IoTable {

    struct Record {
        uint32_t offset;
        uint16_t length, type;
    };

    uint8_t* bytes = nullptr;
    Record* records = nullptr;
    size_t length = 0, count = 0;
    bool understood = false;

    IoTable() = default;
    IoTable(const IoTable&) = delete;
    IoTable& operator=(const IoTable&) = delete;

    ~IoTable() {
        reset();
    }

    void reset() {
        memory::deallocate(bytes);
        memory::deallocate(records);
        bytes = nullptr;
        records = nullptr;
        length = count = 0;
        understood = false;
    }
};

struct IoFirmware {
    Ecam* ecam = nullptr;
    size_t ecam_count = 0;
    IoTable mcfg, dmar, ivrs;

    ~IoFirmware() {
        memory::deallocate(ecam);
    }

    void reset() {
        memory::deallocate(ecam);
        ecam = nullptr;
        ecam_count = 0;
        mcfg.reset();
        dmar.reset();
        ivrs.reset();
    }
};

// Bounded reads, full checksum, transactional output. An absent optional table
// is represented by length==0. Unknown length-delimited records are preserved.
Error read_io_table(Reader reader, uint64_t address, IoKind kind, IoTable& output);
// Input must be an MCFG table returned by read_io_table. Only count entries
// are published; count stays zero on failure, even if scratch entries were written.
Error decode_ecam(const IoTable& table, Ecam* output, size_t capacity, size_t& count);
}
