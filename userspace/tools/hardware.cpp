#include <tunix/hardware_info.h>
#include <stdio.h>
#include <string.h>

namespace {
const char* state(unsigned value) {
    return value == TU_HARDWARE_COMPLETE  ? "complete"
           : value == TU_HARDWARE_PARTIAL ? "partial"
                                          : "unavailable";
}

// CPUID vendor bytes are observable input, including on virtual platforms.
void clean(char* text) {
    for (; *text; ++text)
        if (*text < 32 || *text > 126 || *text == '"' || *text == '\\')
            *text = '?';
}
}

int hardware_main(int argc, char** argv, bool cpu) {
    bool json = false;
    if (argc == 2 && !strcmp(argv[1], "--json"))
        json = true;
    else if (argc != 1) {
        fprintf(stderr, "usage: %s [--json]\n", cpu ? "lscpu" : "lspci");
        return 2;
    }
    struct tunix_hardware_query q{};
    q.version = TU_HARDWARE_VERSION;
    q.bytes = sizeof(q);
    q.kind = cpu ? TU_HARDWARE_CPU : TU_HARDWARE_PCI;
    bool first = true, header = false;
    unsigned discovery = TU_HARDWARE_UNAVAILABLE;
    do {
        if (tunix_hardware_query(&q)) {
            perror("hardware query");
            return 1;
        }
        if (!header) {
            discovery = q.status;
            if (json)
                printf("{\"version\":1,\"status\":\"%s\",\"total\":%u,\"records\":[",
                       state(q.status), q.total);
            else {
                printf("%s: %s, %u records\n", cpu ? "CPU" : "PCI", state(q.status), q.total);
                puts(
                    cpu ? "CPU APIC VENDOR        SIGNATURE CORE PACKAGE LLC-KiB PCID-active CET-active"
                        : "ADDRESS       VENDOR:DEVICE CLASS:REV");
            }
            header = true;
        }
        for (unsigned i = 0; i < q.count; ++i) {
            if (json && !first)
                putchar(',');
            first = false;
            if (cpu) {
                auto& r = q.records.cpus[i];
                r.vendor[sizeof(r.vendor) - 1] = 0;
                clean(r.vendor);
                if (json) {
                    printf(
                        "{\"cpu\":%u,\"apic\":%u,\"vendor\":\"%s\",\"signature\":%u,\"valid\":%u,"
                        "\"core\":%u,\"package\":%u,\"llc_bytes\":%llu,\"siblings\":%llu,"
                        "\"llc_cpus\":%llu,\"advertised\":%llu,\"enabled\":%llu}",
                        r.cpu, r.apic, r.vendor, r.signature, r.valid, r.core, r.package,
                        (unsigned long long)r.llc_bytes, (unsigned long long)r.siblings,
                        (unsigned long long)r.llc_cpus, (unsigned long long)r.advertised,
                        (unsigned long long)r.enabled);
                } else {
                    char core[24] = "?", package[24] = "?", cache[24] = "?";
                    if (r.valid & TU_CPU_CORE_KNOWN)
                        snprintf(core, sizeof(core), "%u", r.core);
                    if (r.valid & TU_CPU_PACKAGE_KNOWN)
                        snprintf(package, sizeof(package), "%u", r.package);
                    if (r.valid & TU_CPU_CACHE_KNOWN)
                        snprintf(cache, sizeof(cache), "%llu",
                                 (unsigned long long)(r.llc_bytes / 1024));
                    printf("%3u %4u %-13s %08x %4s %7s %7s %11u %10u\n", r.cpu, r.apic, r.vendor,
                           r.signature, core, package, cache,
                           unsigned(bool(r.enabled & TU_ENABLED_PCID)),
                           unsigned(bool(r.enabled & TU_ENABLED_CET)));
                    printf(
                        "    advertised: PCID=%u INVPCID=%u WAITPKG=%u MWAITX=%u CLFLUSHOPT=%u PREFETCHW=%u\n",
                        unsigned(bool(r.advertised & TU_HW_PCID)),
                        unsigned(bool(r.advertised & TU_HW_INVPCID)),
                        unsigned(bool(r.advertised & TU_HW_WAITPKG)),
                        unsigned(bool(r.advertised & TU_HW_MWAITX)),
                        unsigned(bool(r.advertised & TU_HW_CLFLUSHOPT)),
                        unsigned(bool(r.advertised & TU_HW_PREFETCHW)));
                }
            } else {
                const auto& r = q.records.pci[i];
                if (json)
                    printf(
                        "{\"identity\":%llu,\"segment\":%u,\"bus\":%u,\"slot\":%u,\"function\":%u,"
                        "\"vendor\":%u,\"device\":%u,\"class_revision\":%u,\"flags\":%u}",
                        (unsigned long long)r.identity, r.segment, r.bus, r.slot, r.function,
                        r.vendor, r.device, r.class_revision, r.flags);
                else
                    printf("%04x:%02x:%02x.%u %04x:%04x     %06x:%02x%s\n", r.segment, r.bus,
                           r.slot, r.function, r.vendor, r.device, r.class_revision >> 8,
                           r.class_revision & 255,
                           r.flags & TU_PCI_DIAGNOSTIC_ONLY ? " diagnostic-only" : "");
            }
        }
    } while (q.count);
    if (json)
        puts("]}");
    return fflush(stdout) || ferror(stdout) || discovery != TU_HARDWARE_COMPLETE ? 1 : 0;
}
