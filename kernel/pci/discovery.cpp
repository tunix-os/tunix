#include <kernel/pci.hpp>

namespace kernel::pci {
bool valid_access(Address a, uint16_t offset, unsigned width, unsigned limit) {
    return a.device < 32 && a.function < 8 && (width == 1 || width == 2 || width == 4) &&
           offset % width == 0 && offset < limit && width <= limit - offset;
}

bool ecam_address(const acpi::Ecam& e, Address a, uint16_t offset, unsigned width,
                  uint64_t& physical) {
    if (!valid_access(a, offset, width, 4096) || a.segment != e.segment || a.bus < e.first_bus ||
        a.bus > e.last_bus || (e.base & ((1u << 20) - 1))) {
        return false;
    }
    const uint64_t displacement = (uint64_t(a.bus) << 20) + (uint64_t(a.device) << 15) +
                                  (uint64_t(a.function) << 12) + offset;
    if (e.base > UINT64_MAX - displacement || width > UINT64_MAX - e.base - displacement) {
        return false;
    }
    physical = e.base + displacement;
    return true;
}

bool ecam_bounds(const acpi::Ecam& e, uint64_t& begin, uint64_t& end) {
    if (!e.base || e.first_bus > e.last_bus || (e.base & ((1ull << 20) - 1))) {
        return false;
    }
    const uint64_t length = (uint64_t(e.last_bus) + 1) << 20;
    if (e.base > UINT64_MAX - length) {
        return false;
    }
    begin = e.base + (uint64_t(e.first_bus) << 20);
    end = e.base + length;
    return true;
}

const acpi::Ecam* ecam_for_bus(const acpi::Ecam* entries, size_t count, uint16_t segment,
                               uint8_t bus) {
    const acpi::Ecam* found = nullptr;
    for (size_t i = 0; i < count; ++i) {
        const auto& e = entries[i];
        if (e.segment == segment && e.first_bus <= bus && bus <= e.last_bus) {
            if (found) {
                return nullptr;
            }
            found = &e;
        }
    }
    return found;
}

bool valid_ecam_layout(const acpi::Ecam* entries, size_t count) {
    if (count > acpi::IoFirmware::max_ecam || (count && !entries)) {
        return false;
    }
    for (size_t i = 0; i < count; ++i) {
        uint64_t begin, end;
        if (!ecam_bounds(entries[i], begin, end)) {
            return false;
        }
        for (size_t j = 0; j < i; ++j) {
            uint64_t other_begin, other_end;
            if (!ecam_bounds(entries[j], other_begin, other_end) ||
                (begin < other_end && other_begin < end) ||
                (entries[i].segment == entries[j].segment &&
                 entries[i].first_bus <= entries[j].last_bus &&
                 entries[j].first_bus <= entries[i].last_bus)) {
                return false;
            }
        }
    }
    return true;
}

EcamRegion decode_ecam_region(const acpi::Ecam* entries, size_t count, uint64_t physical,
                             uint64_t bytes, Address& address, uint16_t& offset) {
    address = {};
    offset = 0;
    if (!bytes || bytes > UINT64_MAX - physical || !valid_ecam_layout(entries, count)) {
        return EcamRegion::invalid;
    }
    for (size_t i = 0; i < count; ++i) {
        uint64_t begin, end;
        if (!ecam_bounds(entries[i], begin, end)) {
            return EcamRegion::invalid;
        }
        if (physical >= end || physical + bytes <= begin) {
            continue;
        }
        if (physical < begin || physical + bytes > end || bytes > 4096 - (physical & 4095)) {
            return EcamRegion::invalid;
        }
        const auto relative = physical - entries[i].base;
        address = {entries[i].segment, uint8_t(relative >> 20),
                   uint8_t((relative >> 15) & 31), uint8_t((relative >> 12) & 7)};
        offset = relative & 4095;
        return EcamRegion::configuration;
    }
    return EcamRegion::memory;
}

namespace {
struct Scan {
    Config config;
    Inventory& out;

    bool read(Address a, uint16_t offset, unsigned width, uint32_t& value) {
        out.stopped_at = a;
        out.last_offset = offset;
        const auto limit = config.size ? config.size(config.context, a) : config.bytes;
        return (limit == 256 || limit == 4096) && valid_access(a, offset, width, limit) &&
               config.read && config.read(config.context, a, offset, width, value);
    }

    Error capabilities(Function& f, uint16_t status) {
        bool visited[1024]{};
        uint32_t next = 0;
        if (status & (1u << 4)) {
            if (!read(f.address, 0x34, 1, next)) {
                return Error::inaccessible;
            }
        }
        while (next) {
            if (next < 0x40 || next > 0xfc || next % 4 || visited[next / 4]) {
                return Error::malformed;
            }
            visited[next / 4] = true;
            uint32_t header;
            if (!read(f.address, next, 2, header)) {
                return Error::inaccessible;
            }
            unsigned index = Capability::count, minimum = 2;
            switch (header & 255) {
            case 1:
                index = pm;
                minimum = 8;
                break;
            case 5:
                index = msi;
                minimum = 10;
                break;
            case 0x10:
                index = pcie;
                minimum = 20;
                break;
            case 0x11:
                index = msix;
                minimum = 12;
                break;
            default:
                f.diagnostic_only = true;
                break;
            }
            if (next + minimum > 256) {
                return Error::malformed;
            }
            if (index != Capability::count) {
                if (f.capabilities[index] || (f.ambiguous_capabilities & (1u << index))) {
                    // Keep inventory useful even for duplicate known IDs (the
                    // QEMU AMD IOMMU exposes two MSI entries). No offset may
                    // escape as an unambiguous programming target.
                    f.capabilities[index] = 0;
                    f.ambiguous_capabilities |= 1u << index;
                    f.diagnostic_only = true;
                } else {
                    f.capabilities[index] = next;
                }
            }
            next = (header >> 8) & 255;
        }
        if ((config.size ? config.size(config.context, f.address) : config.bytes) != 4096 ||
            !f.capabilities[pcie]) {
            f.diagnostic_only = true;
            return Error::none;
        }
        next = 0x100;
        while (next) {
            if (next < 0x100 || next > 0xffc || next % 4 || visited[next / 4]) {
                return Error::malformed;
            }
            visited[next / 4] = true;
            uint32_t header;
            if (!read(f.address, next, 4, header)) {
                return Error::inaccessible;
            }
            if (header == 0 || header == UINT32_MAX) {
                // Only an empty first header means no extended capabilities.
                return next == 0x100 ? Error::none : Error::malformed;
            }
            if (!((header >> 16) & 15)) {
                return Error::malformed;
            }
            unsigned index = Capability::count, minimum = 4;
            switch (header & 0xffff) {
            case 0xd:
                index = acs;
                minimum = 8;
                break;
            case 0xe:
                index = ari;
                minimum = 8;
                break;
            case 0xf:
                index = ats;
                minimum = 8;
                break;
            case 0x10:
                index = sriov;
                minimum = 64;
                break;
            case 0x13:
                index = pri;
                minimum = 16;
                break;
            case 0x1b:
                index = pasid;
                minimum = 8;
                break;
            default:
                f.diagnostic_only = true;
                break;
            }
            if (next + minimum > 4096) {
                return Error::malformed;
            }
            if (index != Capability::count) {
                if (f.capabilities[index] || (f.ambiguous_capabilities & (1u << index))) {
                    // Keep inventory useful even for duplicate known IDs (the
                    // QEMU AMD IOMMU exposes two MSI entries). No offset may
                    // escape as an unambiguous programming target.
                    f.capabilities[index] = 0;
                    f.ambiguous_capabilities |= 1u << index;
                    f.diagnostic_only = true;
                } else {
                    f.capabilities[index] = next;
                }
                if (index == ari || index == sriov) {
                    f.diagnostic_only = true;
                }
            }
            next = header >> 20;
        }
        return Error::none;
    }

    Error root(Root root) {
        struct Bus {
            uint8_t number, last;
            uint16_t parent;
        };

        Bus buses[256]{{root.bus, root.last_bus, UINT16_MAX}};
        size_t tail = 1;
        for (size_t head = 0; head < tail; ++head) {
            const Bus bus = buses[head];
            for (unsigned device = 0; device < 32; ++device) {
                unsigned functions = 1;
                for (unsigned fn = 0; fn < functions; ++fn) {
                    Address a{root.segment, bus.number, uint8_t(device), uint8_t(fn)};
                    uint32_t id;
                    if (!read(a, 0, 4, id)) {
                        return Error::inaccessible;
                    }
                    if ((id & 0xffff) == 0xffff) {
                        continue;
                    }
                    if ((id & 0xffff) == 1) { // CRS requires a later bounded retry policy.
                        return Error::inaccessible;
                    }
                    if (out.count == Inventory::capacity) {
                        return Error::limit;
                    }
                    const size_t index = out.count++;
                    Function& f = out.functions[index];
                    f = {};
                    f.address = a;
                    f.vendor = id;
                    f.device_id = id >> 16;
                    f.parent = bus.parent;
                    uint32_t command_status, header;
                    if (!read(a, 4, 4, command_status) || !read(a, 8, 4, f.class_revision) ||
                        !read(a, 0xe, 1, header)) {
                        return Error::inaccessible;
                    }
                    f.command = command_status;
                    f.header = header;
                    if (!fn && (header & 0x80)) {
                        functions = 8;
                    }
                    const unsigned type = header & 0x7f;
                    if (type > 1) {
                        // CardBus and future headers need separate layout decoders.
                        f.diagnostic_only = true;
                        continue;
                    }
                    for (unsigned i = 0; i < (type == 1 ? 2u : 6u); ++i) {
                        if (!read(a, 0x10 + 4 * i, 4, f.bars[i])) {
                            return Error::inaccessible;
                        }
                    }
                    const auto error = capabilities(f, command_status >> 16);
                    if (error != Error::none) {
                        return error;
                    }
                    if (type != 1) {
                        continue;
                    }
                    if ((f.class_revision >> 16) != 0x0604) {
                        return Error::topology;
                    }
                    uint32_t numbers;
                    if (!read(a, 0x18, 4, numbers)) {
                        return Error::inaccessible;
                    }
                    f.secondary = numbers >> 8;
                    f.subordinate = numbers >> 16;
                    if (!f.secondary && !f.subordinate) {
                        f.diagnostic_only = true; // Firmware left this bridge unconfigured.
                        continue;
                    }
                    if (uint8_t(numbers) != bus.number || f.secondary <= bus.number ||
                        f.secondary > f.subordinate || f.subordinate > bus.last) {
                        return Error::topology;
                    }
                    for (size_t prior = 0; prior < tail; ++prior) {
                        const auto& q = buses[prior];
                        if (q.number == f.secondary ||
                            (q.parent != UINT16_MAX &&
                             out.functions[q.parent].parent == bus.parent &&
                             q.number <= f.subordinate && f.secondary <= q.last)) {
                            return Error::topology;
                        }
                    }
                    if (tail == 256) {
                        return Error::limit;
                    }
                    buses[tail++] = {f.secondary, f.subordinate, uint16_t(index)};
                }
            }
        }
        return Error::none;
    }
};
}

Error discover(Config config, const Root* roots, size_t count, Inventory& output) {
    output.count = 0;
    output.stopped_at = {};
    output.last_offset = 0;
    if (!roots || !count || count > 32 || !config.read ||
        (config.bytes != 256 && config.bytes != 4096)) {
        return Error::malformed;
    }
    Scan scan{config, output};
    for (size_t i = 0; i < count; ++i) {
        if (roots[i].bus > roots[i].last_bus) {
            output.count = 0;
            return Error::topology;
        }
        for (size_t j = 0; j < i; ++j) {
            if (roots[i].segment == roots[j].segment && roots[i].bus <= roots[j].last_bus &&
                roots[j].bus <= roots[i].last_bus) {
                output.count = 0;
                return Error::topology;
            }
        }
        const auto error = scan.root(roots[i]);
        if (error != Error::none) {
            output.count = 0;
            return error;
        }
    }
    return Error::none;
}

const char* discovery_state_string(DiscoveryState state) {
    switch (state) {
    case DiscoveryState::disabled:
        return "disabled";
    case DiscoveryState::unavailable:
        return "unavailable";
    case DiscoveryState::unsupported:
        return "unsupported";
    case DiscoveryState::failed:
        return "failed";
    case DiscoveryState::complete:
        return "complete";
    case DiscoveryState::partial:
        return "partial";
    }
    return "invalid";
}

void discover_roots(Config config, const Root* roots, size_t count, Discovery& out,
                    Inventory& scratch) {
    out.inventory.count = 0;
    out.count = 0;
    out.state = DiscoveryState::unavailable;
    if (!count) {
        return;
    }
    out.state = DiscoveryState::failed;
    if (!roots || count > Discovery::max_roots || !config.read ||
        (config.bytes != 256 && config.bytes != 4096) || &scratch == &out.inventory) {
        return;
    }
    // Validate global root topology before issuing any configuration transaction.
    for (size_t i = 0; i < count; ++i) {
        if (roots[i].bus > roots[i].last_bus) {
            return;
        }
        for (size_t j = 0; j < i; ++j) {
            if (roots[i].segment == roots[j].segment && roots[i].bus <= roots[j].last_bus &&
                roots[j].bus <= roots[i].last_bus) {
                return;
            }
        }
    }
    out.count = count;
    size_t complete = 0;
    bool failed = false;
    for (size_t i = 0; i < count; ++i) {
        auto& result = out.roots[i];
        result = {};
        result.root = roots[i];
        result.state = DiscoveryState::unsupported;
        result.first = out.inventory.count;
        bool supported = true;
        for (unsigned bus = roots[i].bus; bus <= roots[i].last_bus; ++bus) {
            const Address a{roots[i].segment, uint8_t(bus), 0, 0};
            const auto limit = config.size ? config.size(config.context, a) : config.bytes;
            supported &= limit == 256 || limit == 4096;
            result.access |= limit == 256 ? 1 : limit == 4096 ? 2 : 0;
        }
        if (!supported) {
            continue;
        }
        result.error = discover(config, roots + i, 1, scratch);
        result.stopped_at = scratch.stopped_at;
        result.last_offset = scratch.last_offset;
        if (result.error == Error::none &&
            scratch.count > Inventory::capacity - out.inventory.count) {
            result.error = Error::limit;
        }
        if (result.error != Error::none) {
            result.state = DiscoveryState::failed;
            failed = true;
            continue;
        }
        for (size_t j = 0; j < scratch.count; ++j) {
            auto function = scratch.functions[j];
            if (function.parent != UINT16_MAX) {
                function.parent += result.first;
            }
            out.inventory.functions[out.inventory.count++] = function;
        }
        result.count = scratch.count;
        result.state = DiscoveryState::complete;
        ++complete;
    }
    out.state = complete == count ? DiscoveryState::complete
                : complete        ? DiscoveryState::partial
                : failed          ? DiscoveryState::failed
                                  : DiscoveryState::unsupported;
}

const char* error_string(Error error) {
    switch (error) {
    case Error::none:
        return "ok";
    case Error::malformed:
        return "malformed configuration";
    case Error::inaccessible:
        return "inaccessible configuration";
    case Error::limit:
        return "inventory limit exceeded";
    case Error::topology:
        return "invalid or overlapping bus routes";
    }
    return "unknown";
}
}
