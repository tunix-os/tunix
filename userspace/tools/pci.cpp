// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <tunix/hardware_info.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

namespace {
struct PciOptions {
    bool json{}, domain{};
    unsigned numeric{}, verbose{};
    const char* path = "/usr/share/pci.ids";
    bool explicit_path{};
    int location[4]{-1, -1, -1, -1};
    int ids[4]{-1, -1, -1, -1}; // Vendor, device, class/subclass, programming interface.
};

bool hex_field(const char* start, const char* end, unsigned digits, int& result) {
    if (start == end || (end - start == 1 && *start == '*')) {
        result = -1;
        return true;
    }
    if (end - start > digits)
        return false;
    int value = 0;
    for (; start != end; ++start) {
        const unsigned c = *start;
        const unsigned n = c >= '0' && c <= '9'                 ? c - '0'
                           : (c | 32) >= 'a' && (c | 32) <= 'f' ? (c | 32) - 'a' + 10
                                                                : 16;
        if (n >= 16)
            return false;
        value = value * 16 + n;
    }
    result = value;
    return true;
}

bool pci_location(const char* value, PciOptions& options) {
    if (!*value)
        return false;
    const auto* end = value + strlen(value);
    if (const auto* dot = strchr(value, '.')) {
        if (!hex_field(dot + 1, end, 1, options.location[3]) || options.location[3] > 7)
            return false;
        end = dot;
    }
    unsigned field = 2;
    for (const char* at = end;;) {
        if (at == value || at[-1] == ':') {
            if (!hex_field(at, end, field == 0 ? 4 : 2, options.location[field]))
                return false;
            if (at == value)
                break;
            if (!field--)
                return false;
            end = at - 1;
        }
        --at;
    }
    return options.location[2] <= 31;
}

bool pci_ids(const char* value, PciOptions& options) {
    if (!*value || !strchr(value, ':'))
        return false;
    for (unsigned i = 0; i < 4; ++i) {
        const auto* colon = strchr(value, ':');
        const auto* end = colon ? colon : value + strlen(value);
        if (!hex_field(value, end, i == 3 ? 2 : 4, options.ids[i]))
            return false;
        if (!colon)
            return true;
        value = colon + 1;
    }
    return false;
}

/** Index the local text database once. Keys keep vendor, device and class
 * namespaces distinct, including IDs whose numeric values happen to match. */
class PciNames {
    struct Name {
        uint64_t key;
        char* text;
    };

    Name* names_{};
    size_t size_{}, capacity_{};

    static int compare(const void* a, const void* b) {
        const auto left = static_cast<const Name*>(a)->key;
        const auto right = static_cast<const Name*>(b)->key;
        return (left > right) - (left < right);
    }

    bool add(uint64_t key, char* text) {
        if (size_ == capacity_) {
            const size_t capacity = capacity_ ? capacity_ * 2 : 256;
            if (capacity < capacity_ || capacity > SIZE_MAX / sizeof(Name))
                return false;
            auto* names = static_cast<Name*>(realloc(names_, capacity * sizeof(Name)));
            if (!names)
                return false;
            names_ = names;
            capacity_ = capacity;
        }
        size_t length = strcspn(text, "\r\n");
        text[length] = 0;
        for (size_t i = 0; i < length; ++i)
            if (unsigned(static_cast<unsigned char>(text[i])) < 32 || text[i] == 127)
                text[i] = ' ';
        auto* copy = strdup(text);
        if (!copy)
            return false;
        names_[size_++] = {key, copy};
        return true;
    }

    const char* find(uint64_t key) const {
        const Name lookup{key, nullptr};
        const auto* name =
            size_ ? static_cast<const Name*>(bsearch(&lookup, names_, size_, sizeof(Name), compare))
                  : nullptr;
        return name ? name->text : nullptr;
    }

public:
    ~PciNames() {
        for (size_t i = 0; i < size_; ++i)
            free(names_[i].text);
        free(names_);
    }

    bool load(const char* path) {
        FILE* input = fopen(path, "r");
        if (!input)
            return false;
        int vendor = -1, pci_class = -1;
        char* line = nullptr;
        size_t capacity = 0;
        bool okay = true;
        for (ssize_t length; (length = getline(&line, &capacity, input)) >= 0;) {
            if (!length || *line == '#' || *line == '\n' || *line == '\r')
                continue;
            const bool nested = *line == '\t';
            const bool class_header = !nested && line[0] == 'C' && line[1] == ' ';
            if (!nested)
                vendor = pci_class = -1;
            if (nested && line[1] == '\t')
                continue; // Subsystem and programming-interface records.
            char* id = line + (class_header ? 2 : unsigned(nested));
            const bool classes = class_header || (nested && pci_class >= 0);
            const unsigned digits = classes ? 2 : 4;
            if (strlen(id) <= digits || id[digits] != ' ')
                continue;
            int number;
            if (!hex_field(id, id + digits, digits, number) || number < 0)
                continue;
            char* name = id + digits;
            while (*name == ' ')
                ++name;
            uint64_t key;
            if (class_header) {
                pci_class = number;
                key = (2ull << 32) | number;
            } else if (!nested) {
                vendor = number;
                key = number;
            } else if (classes) {
                key = (3ull << 32) | unsigned(pci_class << 8 | number);
            } else if (vendor >= 0) {
                key = (1ull << 32) | (uint64_t(vendor) << 16) | unsigned(number);
            } else {
                continue;
            }
            if (!add(key, name)) {
                okay = false;
                break;
            }
        }
        okay = okay && feof(input) && !ferror(input);
        free(line);
        fclose(input);
        if (size_)
            qsort(names_, size_, sizeof(Name), compare);
        return okay;
    }

    const char* vendor(unsigned id) const {
        return find(id);
    }

    const char* device(unsigned vendor, unsigned id) const {
        return find((1ull << 32) | (uint64_t(vendor) << 16) | id);
    }

    const char* classification(unsigned id) const {
        const auto* name = find((3ull << 32) | id);
        return name ? name : find((2ull << 32) | (id >> 8));
    }
};

bool match_pci(const tunix_pci_record& r, const PciOptions& options) {
    const unsigned address[]{r.segment, r.bus, r.slot, r.function};
    const unsigned ids[]{r.vendor, r.device, r.class_revision >> 16, (r.class_revision >> 8) & 255};
    for (unsigned i = 0; i < 4; ++i)
        if ((options.location[i] >= 0 && unsigned(options.location[i]) != address[i]) ||
            (options.ids[i] >= 0 && unsigned(options.ids[i]) != ids[i]))
            return false;
    return true;
}

void pci_record(const tunix_pci_record& r, const tunix_pci_detail& d, const PciOptions& options,
                const PciNames& names, bool show_domain) {
    if (options.json) {
        printf("{\"identity\":%llu,\"segment\":%u,\"bus\":%u,\"slot\":%u,\"function\":%u,"
               "\"vendor\":%u,\"device\":%u,\"class_revision\":%u,\"flags\":%u,"
               "\"capabilities\":%u,\"ambiguous_capabilities\":%u,\"parent\":",
               (unsigned long long)r.identity, r.segment, r.bus, r.slot, r.function, r.vendor,
               r.device, r.class_revision, r.flags, d.capabilities, d.ambiguous);
        if (r.flags & TU_PCI_PARENT_VALID)
            printf("{\"segment\":%u,\"bus\":%u,\"slot\":%u,\"function\":%u}", r.parent_segment,
                   r.parent_bus, r.parent_slot, r.parent_function);
        else
            fputs("null", stdout);
        putchar('}');
        return;
    }
    if (show_domain)
        printf("%04x:", r.segment);
    printf("%02x:%02x.%u ", r.bus, r.slot, r.function);
    const unsigned code = r.class_revision >> 16;
    const auto* type = names.classification(code);
    const auto* vendor = names.vendor(r.vendor);
    const auto* device = names.device(r.vendor, r.device);
    if (options.numeric == 1 || !type)
        printf("%04x: ", code);
    else {
        fputs(type, stdout);
        if (options.numeric == 2)
            printf(" [%04x]", code);
        fputs(": ", stdout);
    }
    if (options.numeric == 1 || (!vendor && !device))
        printf("%04x:%04x", r.vendor, r.device);
    else {
        if (vendor)
            fputs(vendor, stdout);
        else
            printf("Vendor %04x", r.vendor);
        if (device)
            printf(" %s", device);
        else
            printf(" Device %04x", r.device);
        if (options.numeric == 2)
            printf(" [%04x:%04x]", r.vendor, r.device);
    }
    if (r.class_revision & 255)
        printf(" (rev %02x)", r.class_revision & 255);
    putchar('\n');
    if (!options.verbose)
        return;
    printf("    capabilities=%03x ambiguous=%03x", d.capabilities, d.ambiguous);
    if (r.flags & TU_PCI_DIAGNOSTIC_ONLY)
        fputs(" diagnostic-only", stdout);
    if (r.flags & TU_PCI_PARENT_VALID)
        printf(" parent=%04x:%02x:%02x.%u", r.parent_segment, r.parent_bus, r.parent_slot,
               r.parent_function);
    putchar('\n');
}

}

int pci_main(int argc, char** argv) {
    PciOptions options;
    if (argc == 2 && !strcmp(argv[1], "--json"))
        options.json = true;
    else {
        const auto usage = [] {
            fputs("usage: lspci [-Dnv] [-i FILE] [-s SLOT] [-d ID] | --json\n", stderr);
            return 2;
        };
        for (int option; (option = getopt(argc, argv, "Dnvi:s:d:")) != -1;) {
            switch (option) {
            case 'D':
                options.domain = true;
                break;
            case 'n':
                ++options.numeric;
                break;
            case 'v':
                ++options.verbose;
                break;
            case 'i':
                options.path = optarg;
                options.explicit_path = true;
                break;
            case 's':
                if (!pci_location(optarg, options))
                    return usage();
                break;
            case 'd':
                if (!pci_ids(optarg, options))
                    return usage();
                break;
            default:
                return usage();
            }
        }
        if (optind != argc || options.numeric > 2)
            return usage();
    }
    PciNames names;
    if (!options.json && options.numeric != 1 && !names.load(options.path)) {
        const int error = errno;
        if (!options.explicit_path && error == ENOENT) {
            // A persistent root created before the database was bundled can
            // still use the matching kernel's recovery image.
            if (!names.load("/recovery/usr/share/pci.ids") && errno != ENOENT)
                perror("lspci PCI IDs");
        } else {
            perror("lspci PCI IDs");
            if (options.explicit_path)
                return 1;
        }
    }
    struct tunix_hardware_query q{};
    q.version = TU_HARDWARE_VERSION;
    q.bytes = sizeof(q);
    q.kind = TU_HARDWARE_PCI;
    unsigned status = TU_HARDWARE_UNAVAILABLE;
    bool first = true;
    bool domain = options.domain;
    // PCI inventory is boot-published. Inspect all addresses before printing
    // so the presence of a nonzero segment enables domain notation globally.
    if (!options.json && !domain)
        do {
            if (tunix_hardware_query(&q)) {
                perror("PCI inventory");
                return 1;
            }
            for (unsigned i = 0; i < q.count; ++i)
                domain |= q.records.pci[i].segment != 0;
        } while (!domain && q.count);
    q.cursor = q.generation = 0;
    do {
        auto detail = q;
        detail.kind = TU_HARDWARE_PCI_DETAIL;
        const bool details = options.json || options.verbose;
        if (tunix_hardware_query(&q) || (details && tunix_hardware_query(&detail))) {
            perror("PCI inventory");
            return 1;
        }
        if (details &&
            (detail.count != q.count || detail.cursor != q.cursor || detail.total != q.total)) {
            fputs("lspci: detail query disagreed with inventory\n", stderr);
            return 1;
        }
        if (first && options.json)
            printf("{\"version\":1,\"status\":\"%s\",\"total\":%u,\"records\":[",
                   q.status == TU_HARDWARE_COMPLETE  ? "complete"
                   : q.status == TU_HARDWARE_PARTIAL ? "partial"
                                                     : "unavailable",
                   q.total);
        status = q.status;
        for (unsigned i = 0; i < q.count; ++i) {
            if (!match_pci(q.records.pci[i], options))
                continue;
            if (!first && options.json)
                putchar(',');
            const tunix_pci_detail empty{};
            pci_record(q.records.pci[i], details ? detail.records.pci_details[i] : empty, options,
                       names, domain);
            first = false;
        }
    } while (q.count);
    if (options.json)
        puts("]}");
    return fflush(stdout) || ferror(stdout) || status != TU_HARDWARE_COMPLETE ? 1 : 0;
}
