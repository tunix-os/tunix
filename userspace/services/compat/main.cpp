// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "../build_version.hpp"
#include <tunix.h>
#include <tunix/compatibility.h>
#include <tunix/service.h>
#include <tunix/hardware_info.h>
#include <tunix/process_info.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <poll.h>
#include <stdarg.h>

namespace {
struct SnapshotText {
    char* data = nullptr;
    size_t used = 0, capacity = 0;
    bool out_of_memory = false;

    ~SnapshotText() {
        free(data);
    }

    bool append(const char* format, ...) {
        va_list args, copy;
        va_start(args, format);
        va_copy(copy, args);
        const auto available = capacity - used;
        const int length = vsnprintf(available ? data + used : nullptr, available, format, args);
        va_end(args);
        if (length < 0 || size_t(length) >= PTRDIFF_MAX - used) {
            va_end(copy);
            return false;
        }
        if (size_t(length) >= available) {
            const auto needed = used + size_t(length) + 1;
            const size_t growth = capacity ? capacity * 2 : 4096;
            const auto next = growth >= needed && growth <= PTRDIFF_MAX ? growth : needed;
            auto* replacement = static_cast<char*>(realloc(data, next));
            if (!replacement) {
                out_of_memory = true;
                va_end(copy);
                return false;
            }
            data = replacement;
            capacity = next;
            if (vsnprintf(data + used, capacity - used, format, copy) != length) {
                va_end(copy);
                return false;
            }
        }
        va_end(copy);
        used += size_t(length);
        return true;
    }
};

int format(SnapshotText& text, unsigned key) {
    if (key == TU_COMPAT_OSTYPE)
        return text.append("Tunix\n") ? 0 : EOVERFLOW;
    if (key == TU_COMPAT_CPUINFO) {
        struct tunix_hardware_query query{};
        query.version = TU_HARDWARE_VERSION;
        query.bytes = sizeof(query);
        query.kind = TU_HARDWARE_CPU;
        do {
            if (tunix_hardware_query(&query))
                return errno;
            if (query.status != TU_HARDWARE_COMPLETE)
                return EAGAIN;
            for (unsigned i = 0; i < query.count; ++i) {
                const auto& cpu = query.records.cpus[i];
                if (!text.append("processor\t: %u\nvendor_id\t: %.16s\napicid\t\t: %u\n\n", cpu.cpu,
                                 cpu.vendor, cpu.apic))
                    return EOVERFLOW;
            }
        } while (query.count);
        return 0;
    }
    tunix_system_info_v4 info{};
    info.version = 4;
    info.bytes = sizeof(info);
    if (tunix_system_query_v4(&info))
        return errno;
    if (key == TU_COMPAT_MEMINFO) {
        const auto kib = [page = info.page_bytes](uint64_t count) {
            return static_cast<unsigned long long>(count * (page / 1024));
        };
        return text.append("MemTotal: %llu kB\nMemFree: %llu kB\nMemAvailable: %llu kB\n"
                           "Cached: %llu kB\n",
                           kib(info.managed_pages), kib(info.free_pages + info.cached_pages),
                           kib(info.available_pages), kib(info.file_cache_pages))
                   ? 0
                   : EOVERFLOW;
    }
    const unsigned cpus = info.online_cpus;
    if (!cpus)
        return EAGAIN;
    if (key == TU_COMPAT_CPU_ONLINE || key == TU_COMPAT_CPU_PRESENT)
        return (cpus == 1 ? text.append("0\n") : text.append("0-%u\n", cpus - 1)) ? 0 : EOVERFLOW;

    struct Samples {
        tunix_cpu_sample* rows;

        ~Samples() {
            free(rows);
        }
    } sample{static_cast<tunix_cpu_sample*>(calloc(cpus, sizeof(tunix_cpu_sample)))};

    if (!sample.rows)
        return ENOMEM;
    info.capacity = cpus;
    info.rows = uintptr_t(sample.rows);
    if (tunix_system_query_v4(&info))
        return errno;
    if (info.count != cpus || info.online_cpus != cpus)
        return EAGAIN;
    tunix_cpu_times total{};
    for (unsigned i = 0; i < cpus; ++i) {
        if (!(sample.rows[i].info.valid & TU_CPU_MODES_VALID))
            return EAGAIN;
        // Refuse an unrepresentable aggregate rather than wrapping long uptimes.
        if (__builtin_add_overflow(total.user_ns, sample.rows[i].times.user_ns, &total.user_ns) ||
            __builtin_add_overflow(total.kernel_ns, sample.rows[i].times.kernel_ns,
                                   &total.kernel_ns) ||
            __builtin_add_overflow(total.irq_ns, sample.rows[i].times.irq_ns, &total.irq_ns) ||
            __builtin_add_overflow(total.idle_ns, sample.rows[i].times.idle_ns, &total.idle_ns))
            return EOVERFLOW;
    }
    if (key == TU_COMPAT_UPTIME)
        return text.append("%llu.%02llu %llu.%02llu\n",
                           (unsigned long long)(info.sampled_ns / 1000000000),
                           (unsigned long long)(info.sampled_ns / 10000000 % 100),
                           (unsigned long long)(total.idle_ns / 1000000000),
                           (unsigned long long)(total.idle_ns / 10000000 % 100))
                   ? 0
                   : EOVERFLOW;
    if (key != TU_COMPAT_STAT)
        return ENOTSUP;
    const auto line = [&text](const char* name, const tunix_cpu_times& time) {
        // USER_HZ=100 presentation. Unsupported nice/iowait/softirq/steal/guest
        // buckets are zero placeholders, not separately measured Linux counters.
        // Tunix attributes all IRQ work to irq and all user work to user.
        return text.append("%s %llu 0 %llu %llu 0 %llu 0 0 0 0\n", name,
                           (unsigned long long)(time.user_ns / 10000000),
                           (unsigned long long)(time.kernel_ns / 10000000),
                           (unsigned long long)(time.idle_ns / 10000000),
                           (unsigned long long)(time.irq_ns / 10000000));
    };
    if (!line("cpu", total))
        return EOVERFLOW;
    for (unsigned i = 0; i < cpus; ++i) {
        char name[24];
        snprintf(name, sizeof(name), "cpu%u", i);
        if (!line(name, sample.rows[i].times))
            return EOVERFLOW;
    }
    return 0;
}
}

int main(int argc, char** argv) {
    if (tunix::service::report_version(argc, argv, "compat-srv"))
        return 0;
    if (argc != 3 || strcmp(argv[1], "--service-provider") ||
        tunix_service_role() != TU_ROLE_COMPATIBILITY ||
        tunix_compat_control(TU_COMPAT_ENROLL, nullptr))
        return 1;
    const char ready = 1;
    if (write(5, &ready, 1) != 1)
        return 1;
    close(5);
    SnapshotText text;
    for (;;) {
        pollfd stop{4, POLLIN, 0};
        if (poll(&stop, 1, 0) < 0)
            return 1;
        if (stop.revents & (POLLIN | POLLHUP | POLLERR))
            break;
        tunix_compat_request request{};
        if (tunix_compat_control(TU_COMPAT_FETCH, &request)) {
            if (errno == EAGAIN || errno == EINTR)
                continue;
            return 1;
        }
        text.used = 0;
        text.out_of_memory = false;
        const int formatted = format(text, request.key);
        const int error = text.out_of_memory ? ENOMEM : formatted;
        tunix_compat_reply reply{request.instance,      request.request, uintptr_t(text.data),
                                 error ? 0 : text.used, -error,          0};
        int result = tunix_compat_control(TU_COMPAT_REPLY, &reply);
        if (result && errno == ENOMEM) {
            // Complete this open with a resource error and keep the provider online.
            reply.bytes = 0;
            reply.error = -ENOMEM;
            result = tunix_compat_control(TU_COMPAT_REPLY, &reply);
        }
        if (result && errno != EINVAL && errno != EIO)
            return 1;
    }
    return 0;
}
