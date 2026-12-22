// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/acpi.hpp>
#include <kernel/device_contract.hpp>

namespace kernel::acpi {
namespace {
uint64_t value(const uint8_t* p, unsigned n) {
    uint64_t result = 0;
    for (unsigned i = 0; i < n; ++i) {
        result |= uint64_t(p[i]) << (8 * i);
    }
    return result;
}

bool zero(const uint8_t* p, size_t n) {
    for (size_t i = 0; i < n; ++i) {
        if (p[i]) {
            return false;
        }
    }
    return true;
}

bool range(uint64_t base, uint64_t size, uint64_t alignment) {
    return base && size && !(base % alignment) && size <= UINT64_MAX - base;
}

Error scopes(const uint8_t* p, size_t n, unsigned structure, bool& understood) {
    size_t pos = 0;
    while (pos < n) {
        if (n - pos < 6) {
            return Error::malformed;
        }
        const auto* s = p + pos;
        const unsigned length = s[1];
        if (length < 8 || length > n - pos || (length - 6) % 2 || s[3]) {
            return Error::malformed;
        }
        if (s[0] < 1 || s[0] > 5) {
            understood = false;
        }
        if (structure != 6 && s[2]) {
            return Error::malformed;
        }
        for (unsigned i = 6; i < length; i += 2) {
            if (s[i] >= 32 || s[i + 1] >= 8) {
                return Error::malformed;
            }
        }
        // Duplicate paths within one structure cannot establish unique scope.
        for (size_t prior = 0; prior < pos; prior += p[prior + 1]) {
            const auto* q = p + prior;
            if (q[0] != s[0] || q[1] != length || q[4] != s[4] || q[5] != s[5]) {
                continue;
            }
            bool same = true;
            for (unsigned i = 6; i < length; ++i) {
                same &= q[i] == s[i];
            }
            if (same) {
                return Error::duplicate;
            }
        }
        pos += length;
    }
    return Error::none;
}

Error dmar_record(const uint8_t* p, size_t n, unsigned type, bool& understood) {
    size_t start = 0;
    switch (type) {
    case 0: { // DRHD: Size is defined by VT-d 4.0, not a reserved byte.
        if (n < 16 || (p[4] & ~1u) || (p[5] & 0xf0)) {
            return Error::malformed;
        }
        const uint64_t size = 4096ull << p[5];
        if (!range(value(p + 8, 8), size, size)) {
            return Error::malformed;
        }
        start = 16;
        break;
    }
    case 1: { // RMRR has an inclusive limit; check before conversion to end.
        if (n < 24 || !zero(p + 4, 2)) {
            return Error::malformed;
        }
        const uint64_t base = value(p + 8, 8), limit = value(p + 16, 8);
        if (base % 4096 || limit % 4096 != 4095 || limit < base || limit == UINT64_MAX) {
            return Error::malformed;
        }
        start = 24;
        break;
    }
    case 2: // ATSR
    case 5: // SATC
    case 6: // SIDP
        if (n < 8 || p[5] || (type == 6 ? p[4] != 0 : (p[4] & ~1u) != 0)) {
            return Error::malformed;
        }
        start = 8;
        break;
    case 3: // RHSA
        return n == 20 && zero(p + 4, 4) && range(value(p + 8, 8), 4096, 4096) ? Error::none
                                                                               : Error::malformed;
    case 4: // ANDD: NUL-terminated ACPI object name.
        if (n < 9 || !zero(p + 4, 3) || p[n - 1]) {
            return Error::malformed;
        }
        return Error::none;
    default:
        understood = false;
        return Error::none;
    }
    return scopes(p + start, n - start, type, understood);
}

Error ivhd_entries(const uint8_t* p, size_t n, bool& understood) {
    bool pending = false;
    uint16_t first = 0;
    for (size_t pos = 0; pos < n;) {
        const auto* e = p + pos;
        const unsigned type = e[0];
        size_t length = type < 64 ? 4 : 8;
        if (type >= 128) {
            if (type != 0xf0) {
                // Unknown variable entries have no generic length field. Retain
                // the entire IVHD, but never guess how to walk its remainder.
                understood = false;
                return Error::none;
            }
            if (n - pos < 22 || e[20] > 2 || (!e[20] && e[21])) {
                return Error::malformed;
            }
            length = 22 + e[21];
        }
        if (length > n - pos) {
            return Error::malformed;
        }
        const auto id = uint16_t(value(e + 1, 2));
        if (pending && type != 4) {
            return Error::malformed;
        }
        switch (type) {
        case 0:
            if (!zero(e, 4)) {
                return Error::malformed;
            }
            break;
        case 1:
        case 2:
        case 0x46:
        case 0xf0:
            break;
        case 3:
        case 0x43:
        case 0x47:
            pending = true;
            first = id;
            break;
        case 4:
            if (!pending || id < first || e[3]) {
                return Error::malformed;
            }
            pending = false;
            break;
        case 0x42:
            break;
        case 0x48:
            if (id || (e[7] != 1 && e[7] != 2)) {
                understood = false;
            }
            break;
        default:
            understood = false;
            break;
        }
        if ((type == 0x42 || type == 0x43) && (e[4] || e[7])) {
            return Error::malformed;
        }
        if ((type == 0x46 || type == 0x47) && (value(e + 4, 4) & 0x7fffffff)) {
            return Error::malformed;
        }
        pos += length;
    }
    return pending ? Error::malformed : Error::none;
}

Error ivrs_record(const uint8_t* p, size_t n, unsigned type, bool& understood) {
    if (type == 0x10 || type == 0x11 || type == 0x40) {
        const size_t start = type == 0x10 ? 24 : 40;
        if (n < start || !range(value(p + 8, 8), 16384, 16384)) {
            return Error::malformed;
        }
        // Different IVHD formats for one unit are intentional alternatives.
        return ivhd_entries(p + start, n - start, understood);
    }
    if (type >= 0x20 && type <= 0x22) {
        if (n != 32 || !zero(p + 10, 6) || (p[1] & 0xf0) || !value(p + 24, 8) ||
            value(p + 24, 8) > UINT64_MAX - value(p + 16, 8) ||
            (type == 0x22 && value(p + 6, 2) < value(p + 4, 2))) {
            return Error::malformed;
        }
        return Error::none;
    }
    understood = false;
    return Error::none;
}

Error validate(IoKind kind, IoTable& out) {
    const auto* p = out.bytes;
    const char* name = kind == IoKind::mcfg ? "MCFG" : kind == IoKind::dmar ? "DMAR" : "IVRS";
    for (unsigned i = 0; i < 4; ++i) {
        if (p[i] != name[i]) {
            return Error::malformed;
        }
    }
    uint8_t sum = 0;
    for (size_t i = 0; i < out.length; ++i) {
        sum += p[i];
    }
    if (sum) {
        return Error::checksum;
    }
    // Accept the known DMAR structure subset also in revision-2 firmware.
    // Record validation still rejects unknown layouts; revision alone confers
    // no ownership. Intel VT-d specifies revision 1; physical firmware may use 2.
    out.understood = p[8] == 1 || (kind != IoKind::mcfg && p[8] == 2);
    if (kind == IoKind::mcfg) {
        if (out.length < 44 || (out.length - 44) % 16 || !zero(p + 36, 8)) {
            return Error::malformed;
        }
    } else {
        if (out.length < 48 ||
            !zero(p + (kind == IoKind::dmar ? 38 : 40), kind == IoKind::dmar ? 10 : 8)) {
            return Error::malformed;
        }
        if (kind == IoKind::dmar && (p[36] < 31 || p[36] > 63)) {
            return Error::malformed;
        }
    }
    // Count only complete records before allocating their index. Offsets are
    // as wide as the ACPI table length, even though each record length is u16.
    const size_t first = kind == IoKind::mcfg ? 44 : 48;
    size_t records = 0;
    for (size_t pos = first; pos < out.length; ++records) {
        if (out.length - pos < 4)
            return Error::malformed;
        const size_t length = kind == IoKind::mcfg ? 16 : value(p + pos + 2, 2);
        if (length < 4 || length > out.length - pos)
            return Error::malformed;
        pos += length;
    }
    if (records) {
        out.records = static_cast<IoTable::Record*>(
            memory::allocate_zeroed(records, sizeof(IoTable::Record)));
        if (!out.records)
            return Error::limit;
    }
    for (size_t pos = first; pos < out.length;) {
        if (out.length - pos < 4) {
            return Error::malformed;
        }
        const auto* r = p + pos;
        const unsigned type = kind == IoKind::ivrs ? r[0] : value(r, 2);
        const size_t length = kind == IoKind::mcfg ? 16 : value(r + 2, 2);
        if (length < 4 || length > out.length - pos) {
            return Error::malformed;
        }
        Error error = Error::none;
        if (kind == IoKind::dmar) {
            error = dmar_record(r, length, type, out.understood);
        } else if (kind == IoKind::ivrs) {
            if (p[8] == 1 && type == 0x40) {
                return Error::malformed;
            }
            error = ivrs_record(r, length, type, out.understood);
        }
        if (error != Error::none) {
            return error;
        }
        // A unit may have alternative AMD formats, but duplicate definitions
        // within one format (or two Intel include-all units) are ambiguous.
        const bool unit = (kind == IoKind::dmar && type == 0) ||
                          (kind == IoKind::ivrs && (type == 0x10 || type == 0x11 || type == 0x40));
        for (size_t i = 0; unit && i < out.count; ++i) {
            const auto& prior = out.records[i];
            const auto* q = p + prior.offset;
            if (kind == IoKind::dmar && type == 0 && prior.type == 0 &&
                (value(q + 8, 8) == value(r + 8, 8) ||
                 ((q[4] & r[4] & 1) && value(q + 6, 2) == value(r + 6, 2)))) {
                return Error::duplicate;
            }
            if (kind == IoKind::ivrs && (type == 0x10 || type == 0x11 || type == 0x40) &&
                prior.type == type &&
                (value(q + 8, 8) == value(r + 8, 8) ||
                 (value(q + 4, 2) == value(r + 4, 2) && value(q + 16, 2) == value(r + 16, 2)))) {
                return Error::duplicate;
            }
        }
        out.records[out.count++] = {uint32_t(pos), uint16_t(length), uint16_t(type)};
        pos += length;
    }
    return Error::none;
}
}

Error read_io_table(Reader reader, uint64_t address, IoKind kind, IoTable& output) {
    output.reset();
    if (!address || address > UINT64_MAX - 36 || !reader.copy) {
        return Error::malformed;
    }
    Error error = Error::none;
    uint8_t header[36];
    if (!reader.copy(reader.context, address, header, sizeof(header))) {
        error = Error::inaccessible;
    } else {
        const auto length = value(header + 4, 4);
        if (length < 36 || length > UINT64_MAX - address) {
            error = Error::malformed;
        } else if (!(output.bytes = static_cast<uint8_t*>(memory::allocate(length)))) {
            error = Error::limit;
        } else {
            output.length = length;
            for (unsigned i = 0; i < sizeof(header); ++i)
                output.bytes[i] = header[i];
            for (size_t pos = 36; pos < length;) {
                const size_t amount = length - pos < 256 ? length - pos : 256;
                if (!reader.copy(reader.context, address + pos, output.bytes + pos, amount)) {
                    error = Error::inaccessible;
                    break;
                }
                pos += amount;
            }
            if (error == Error::none) {
                error = validate(kind, output);
            }
        }
    }
    if (error != Error::none) {
        output.reset();
    }
    return error;
}

Error decode_ecam(const IoTable& table, Ecam* output, size_t capacity, size_t& count) {
    count = 0;
    if (!table.understood || table.count > capacity) {
        return table.count > capacity ? Error::limit : Error::malformed;
    }
    for (size_t i = 0; i < table.count; ++i) {
        const auto* p = table.bytes + table.records[i].offset;
        const Ecam e{value(p, 8), uint16_t(value(p + 8, 2)), p[10], p[11]};
        if (e.first_bus > e.last_bus || !zero(p + 12, 4) ||
            !range(e.base, (uint64_t(e.last_bus) + 1) << 20, 1ull << 20)) {
            return Error::malformed;
        }
        const device::Range window{e.base + (uint64_t(e.first_bus) << 20),
                                   e.base + ((uint64_t(e.last_bus) + 1) << 20)};
        for (size_t j = 0; j < i; ++j) {
            const auto& q = output[j];
            const device::Range other{q.base + (uint64_t(q.first_bus) << 20),
                                      q.base + ((uint64_t(q.last_bus) + 1) << 20)};
            if (window.overlaps(other) || (q.segment == e.segment && q.first_bus <= e.last_bus &&
                                           e.first_bus <= q.last_bus)) {
                return Error::duplicate;
            }
        }
        output[i] = e;
    }
    count = table.count;
    return Error::none;
}
}
