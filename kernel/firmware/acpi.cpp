// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/acpi.hpp>

namespace kernel::acpi {
namespace {
uint16_t u16(const uint8_t* p) {
    return uint16_t(p[0]) | uint16_t(p[1]) << 8;
}

uint32_t u32(const uint8_t* p) {
    return u16(p) | uint32_t(u16(p + 2)) << 16;
}

uint64_t u64(const uint8_t* p) {
    return u32(p) | uint64_t(u32(p + 4)) << 32;
}

bool signature(const uint8_t* p, const char* s, size_t n) {
    for (size_t i = 0; i < n; ++i)
        if (p[i] != uint8_t(s[i]))
            return false;
    return true;
}

uint8_t sum(const uint8_t* p, size_t n) {
    uint8_t value = 0;
    for (size_t i = 0; i < n; ++i)
        value += p[i];
    return value;
}

void clear(Platform& p) {
    p.io.reset();
    p.processors.reset();
    p.io_apics.reset();
    p.overrides.reset();
    p.nmis.reset();
    p.hpets.reset();
    auto* bytes = reinterpret_cast<volatile uint8_t*>(static_cast<PlatformData*>(&p));
    for (size_t i = 0; i < sizeof(PlatformData); ++i)
        bytes[i] = 0;
}

bool flags_valid(uint16_t flags) {
    return (flags & 3) != 2 && ((flags >> 2) & 3) != 2;
}

Gas gas(const uint8_t* p) {
    return {u64(p + 4), p[0], p[1], p[2], p[3]};
}

// Keep physical reads behind the supplied Reader. Parse into bounded value
// arrays so no firmware pointer or unvalidated topology escapes discovery.
struct Parser {
    Reader reader;
    Platform& out;
    Error error = Error::none;

    bool read(uint64_t address, void* dst, size_t size) {
        if (!address || size > UINT64_MAX - address) {
            error = Error::malformed;
            return false;
        }
        if (!reader.copy || !reader.copy(reader.context, address, dst, size)) {
            error = Error::inaccessible;
            return false;
        }
        return true;
    }

    // Validate the complete table checksum in small chunks before reading its
    // payload. Firmware lengths never dictate an unbounded stack allocation.
    bool table(uint64_t address, uint8_t (&header)[36], uint32_t& length) {
        if (!read(address, header, sizeof(header)))
            return false;
        length = u32(header + 4);
        if (length < 36 || length > UINT64_MAX - address) {
            error = Error::malformed;
            return false;
        }
        uint8_t bytes[256], checksum = 0;
        for (uint32_t offset = 0; offset < length;) {
            const size_t count = length - offset < sizeof(bytes) ? length - offset : sizeof(bytes);
            if (!read(address + offset, bytes, count))
                return false;
            checksum += sum(bytes, count);
            offset += count;
        }
        if (checksum) {
            error = Error::checksum;
            return false;
        }
        return true;
    }

    Error processor(uint32_t uid, uint32_t id, uint32_t flags) {
        for (size_t i = 0; i < out.processor_count; ++i)
            if (out.processors[i].apic_id == id || out.processors[i].uid == uid)
                return Error::duplicate;
        if (!out.processors.append(out.processor_count,
                                   {uid, id, bool(flags & 1), bool(flags & 2)}))
            return Error::limit;
        return Error::none;
    }

    // MADT entries use independent length fields. Check each known minimum
    // size and skip unknown entries by their length for forward compatibility.
    Error madt(uint64_t address, uint32_t length) {
        uint8_t bytes[16];
        if (length < 44)
            return Error::malformed;
        if (!read(address + 36, bytes, 8))
            return error;
        out.local_apic_address = u32(bytes);
        out.legacy_pic = u32(bytes + 4) & 1;
        bool address_override = false;
        for (uint32_t offset = 44; offset < length;) {
            if (length - offset < 2)
                return Error::malformed;
            if (!read(address + offset, bytes, 2))
                return error;
            const unsigned type = bytes[0], size = bytes[1];
            if (size < 2 || size > length - offset)
                return Error::malformed;
            unsigned needed = 2;
            switch (type) {
            case 0:
                needed = 8;
                break;
            case 1:
                needed = 12;
                break;
            case 2:
                needed = 10;
                break;
            case 3:
                needed = 8;
                break;
            case 4:
                needed = 6;
                break;
            case 5:
            case 10:
                needed = 12;
                break;
            case 9:
                needed = 16;
                break;
            default:
                break; // Unknown future structures are length-delimited.
            }
            if (size < needed)
                return Error::malformed;
            if (!read(address + offset, bytes, needed))
                return error;
            if (type == 0 || type == 9) {
                // Broadcast/sentinel IDs do not identify processors. Physical
                // firmware commonly repeats these in unpopulated CPU slots.
                // Validate the record length first, but do not publish such
                // entries or let them collide with usable processor IDs.
                if ((type == 0 && bytes[3] == 0xff) ||
                    (type == 9 && u32(bytes + 4) == UINT32_MAX)) {
                    offset += size;
                    continue;
                }
                const auto result =
                    type == 0 ? processor(bytes[2], bytes[3], u32(bytes + 4))
                              : processor(u32(bytes + 12), u32(bytes + 4), u32(bytes + 8));
                if (result != Error::none)
                    return result;
            } else if (type == 1) {
                const auto mmio = u32(bytes + 4), base = u32(bytes + 8);
                if (!mmio || (mmio & 4095))
                    return Error::malformed;
                for (size_t i = 0; i < out.io_apic_count; ++i)
                    if (out.io_apics[i].id == bytes[2] || out.io_apics[i].base.value == base ||
                        out.io_apics[i].address == mmio)
                        return Error::duplicate;
                if (!out.io_apics.append(out.io_apic_count, {mmio, {base}, bytes[2]}))
                    return Error::limit;
            } else if (type == 2) {
                const auto flags = u16(bytes + 8);
                if (bytes[2] != 0 || !flags_valid(flags))
                    return Error::malformed;
                for (size_t i = 0; i < out.override_count; ++i)
                    if (out.overrides[i].source == bytes[3])
                        return Error::duplicate;
                // SCI sources may lie above the legacy ISA range. Retain the
                // source byte even if the FADT comes later in the root table.
                if (!out.overrides.append(out.override_count, {{u32(bytes + 4)}, flags, bytes[3]}))
                    return Error::limit;
            } else if (type == 5) {
                if (address_override)
                    return Error::duplicate;
                address_override = true;
                out.local_apic_address = u64(bytes + 4);
            } else if (type == 3 || type == 4 || type == 10) {
                Nmi n{};
                n.local = type != 3;
                n.flags = u16(bytes + (type == 4 ? 3 : 2));
                if (!flags_valid(n.flags))
                    return Error::malformed;
                if (type == 3)
                    n.gsi = {u32(bytes + 4)};
                else {
                    n.uid = type == 4 ? bytes[2] : u32(bytes + 4);
                    n.all_processors = n.uid == (type == 4 ? 255u : UINT32_MAX);
                    n.lint = bytes[type == 4 ? 5 : 8];
                    if (n.lint > 1)
                        return Error::malformed;
                }
                if (!out.nmis.append(out.nmi_count, n))
                    return Error::limit;
            }
            offset += size;
        }
        if (!out.local_apic_address || (out.local_apic_address & 4095) || !out.processor_count)
            return Error::malformed;
        return Error::none;
    }

    // Prefer the extended timer GAS when present, otherwise accept the legacy
    // I/O-port description. Hardware-reduced ACPI may have no PM timer.
    Error fadt(uint64_t address, uint32_t length) {
        if (length < 116)
            return Error::malformed;
        uint8_t bytes[116];
        if (!read(address, bytes, sizeof(bytes)))
            return error;
        out.has_fadt = true;
        out.sci_interrupt = u16(bytes + 46);
        out.rtc_century = bytes[8] >= 2 ? bytes[108] : 0;
        out.fadt_flags = u32(bytes + 112);
        out.boot_architecture = bytes[8] >= 2 ? u16(bytes + 109) : 0;
        out.pm_timer_32bit = out.fadt_flags & (1u << 8);
        if (out.fadt_flags & (1u << 20))
            return Error::none; // Hardware-reduced ACPI.
        out.facs_address = u32(bytes + 36);
        // Match pinned uACPI's compatibility rule: prefer the legacy FACS
        // pointer when nonzero, otherwise use the extended pointer if present.
        if (!out.facs_address && bytes[8] >= 2 && length >= 140) {
            uint8_t extended[8];
            if (!read(address + 132, extended, sizeof(extended))) {
                return error;
            }
            out.facs_address = u64(extended);
        }
        Gas timer{};
        if (u32(bytes + 76) && bytes[91] == 4)
            timer = {u32(bytes + 76), 1, 32, 0, 3};
        if (bytes[8] >= 2 && length >= 220) {
            uint8_t extended[12];
            if (!read(address + 208, extended, sizeof(extended)))
                return error;
            if (u64(extended + 4))
                timer = gas(extended);
        }
        if (timer.address) {
            if (timer.space > 1 || timer.offset || timer.width != 32 ||
                (timer.access != 0 && timer.access != 3) || timer.address > UINT64_MAX - 4 ||
                (timer.space == 1 && timer.address > 0xfffc))
                return Error::malformed;
            out.pm_timer = timer;
        }
        return Error::none;
    }

    Error hpet(uint64_t address, uint32_t length) {
        if (length < 56)
            return Error::malformed;
        uint8_t bytes[20];
        if (!read(address + 36, bytes, sizeof(bytes)))
            return error;
        const auto registers = gas(bytes + 4);
        if (registers.space != 0 || !registers.address || (registers.address & 4095) ||
            registers.offset || registers.address > UINT64_MAX - 1024)
            return Error::malformed;
        for (size_t i = 0; i < out.hpet_count; ++i)
            if (out.hpets[i].number == bytes[16] ||
                out.hpets[i].registers.address == registers.address)
                return Error::duplicate;
        if (!out.hpets.append(out.hpet_count,
                              {registers, u32(bytes), u16(bytes + 17), bytes[16], bytes[19]}))
            return Error::limit;
        return Error::none;
    }

    // Validate both legacy and extended RSDP checksums before following the
    // root table. XSDT entries carry full 64-bit physical addresses.
    Error run(memory::ByteView rsdp) {
        if (!rsdp.data)
            return Error::no_rsdp;
        if (rsdp.size < 20 || !signature(rsdp.data, "RSD PTR ", 8))
            return Error::malformed;
        if (sum(rsdp.data, 20))
            return Error::checksum;
        uint64_t root = u32(rsdp.data + 16);
        if (rsdp.data[15] >= 2) {
            if (rsdp.size < 36)
                return Error::malformed;
            const auto length = u32(rsdp.data + 20);
            if (length < 36 || length > rsdp.size)
                return Error::malformed;
            if (sum(rsdp.data, length))
                return Error::checksum;
            if (u64(rsdp.data + 24)) {
                root = u64(rsdp.data + 24);
                out.used_xsdt = true;
            }
        }
        uint8_t header[36];
        uint32_t length;
        if (!table(root, header, length))
            return error;
        if (!signature(header, out.used_xsdt ? "XSDT" : "RSDT", 4))
            return Error::malformed;
        out.rsdp_revision = rsdp.data[15];
        for (size_t i = 0; i < 6; ++i) {
            const auto c = header[10 + i];
            out.oem_id[i] = c >= 32 && c <= 126 ? c : '?';
        }
        for (size_t i = 0; i < 8; ++i) {
            const auto c = header[16 + i];
            out.oem_table_id[i] = c >= 32 && c <= 126 ? c : '?';
        }
        const size_t stride = out.used_xsdt ? 8 : 4;
        if ((length - 36) % stride)
            return Error::malformed;
        const auto count = (length - 36) / stride;
        bool have_madt = false;
        for (size_t i = 0; i < count; ++i) {
            uint8_t pointer[8];
            if (!read(root + 36 + i * stride, pointer, stride))
                return error;
            const auto address = stride == 8 ? u64(pointer) : u32(pointer);
            uint32_t child_length;
            if (address == root)
                return Error::malformed;
            if (!table(address, header, child_length))
                return error;
            Error result = Error::none;
            if (signature(header, "APIC", 4)) {
                if (have_madt)
                    return Error::duplicate;
                have_madt = true;
                result = madt(address, child_length);
            } else if (signature(header, "FACP", 4)) {
                if (out.has_fadt)
                    return Error::duplicate;
                result = fadt(address, child_length);
            } else if (signature(header, "HPET", 4)) {
                result = hpet(address, child_length);
            } else if (signature(header, "MCFG", 4)) {
                if (out.io.mcfg.length) {
                    return Error::duplicate;
                }
                result = read_io_table(reader, address, IoKind::mcfg, out.io.mcfg);
                if (result == Error::none) {
                    const auto entries = out.io.mcfg.count;
                    if (entries) {
                        out.io.ecam =
                            static_cast<Ecam*>(memory::allocate_zeroed(entries, sizeof(Ecam)));
                        if (!out.io.ecam)
                            return Error::limit;
                    }
                    result = decode_ecam(out.io.mcfg, out.io.ecam, entries, out.io.ecam_count);
                }
            } else if (signature(header, "DMAR", 4)) {
                if (out.io.dmar.length) {
                    return Error::duplicate;
                }
                result = read_io_table(reader, address, IoKind::dmar, out.io.dmar);
            } else if (signature(header, "IVRS", 4)) {
                if (out.io.ivrs.length) {
                    return Error::duplicate;
                }
                result = read_io_table(reader, address, IoKind::ivrs, out.io.ivrs);
            }
            if (result != Error::none)
                return result;
        }
        return have_madt ? Error::none : Error::missing_madt;
    }
};
}

// Discovery is transactional for consumers: clear partial topology on any
// error rather than leaving apparently usable resources from a failed parse.
Error discover(memory::ByteView rsdp, Reader reader, Platform& output) {
    clear(output);
    Parser parser{reader, output};
    const auto result = parser.run(rsdp);
    if (result != Error::none)
        clear(output);
    return result;
}

const char* error_string(Error error) {
    switch (error) {
    case Error::none:
        return "ok";
    case Error::no_rsdp:
        return "no Multiboot ACPI RSDP";
    case Error::malformed:
        return "malformed or unsupported firmware layout";
    case Error::checksum:
        return "bad checksum";
    case Error::inaccessible:
        return "table outside readable firmware memory";
    case Error::limit:
        return "firmware resource limit exceeded";
    case Error::duplicate:
        return "duplicate firmware resource";
    case Error::missing_madt:
        return "missing MADT";
    }
    return "unknown";
}
}
