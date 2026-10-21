#pragma once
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
    static constexpr size_t capacity = 16384, max_records = 128;

    struct Record {
        uint16_t offset, length, type;
    };

    uint8_t bytes[capacity];
    Record records[max_records];
    size_t length, count;
    bool understood; // False if a revision/record/entry needs a future decoder.
};

struct IoFirmware {
    static constexpr size_t max_ecam = 32;
    Ecam ecam[max_ecam];
    size_t ecam_count;
    IoTable mcfg, dmar, ivrs;
};

// Bounded reads, full checksum, transactional output. An absent optional table
// is represented by length==0. Unknown length-delimited records are preserved.
Error read_io_table(Reader reader, uint64_t address, IoKind kind, IoTable& output);
// Input must be an MCFG table returned by read_io_table. Only count entries
// are published; count stays zero on failure, even if scratch entries were written.
Error decode_ecam(const IoTable& table, Ecam* output, size_t capacity, size_t& count);
}
