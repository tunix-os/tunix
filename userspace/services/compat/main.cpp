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
char text[64 * 1024];
size_t used;

bool append(const char* format, ...) {
    va_list args;
    va_start(args, format);
    int size = vsnprintf(text + used, sizeof(text) - used, format, args);
    va_end(args);
    if (size < 0 || size_t(size) >= sizeof(text) - used)
        return false;
    used += size;
    return true;
}

int format(unsigned key) {
    used = 0;
    if (key == TU_COMPAT_OSTYPE)
        return append("Tunix\n") ? 0 : EOVERFLOW;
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
                if (!append("processor\t: %u\nvendor_id\t: %.16s\napicid\t\t: %u\n\n", cpu.cpu,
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
    const unsigned cpus = info.online_cpus;
    if (!cpus)
        return EAGAIN;
    if (key == TU_COMPAT_CPU_ONLINE || key == TU_COMPAT_CPU_PRESENT)
        return (cpus == 1 ? append("0\n") : append("0-%u\n", cpus - 1)) ? 0 : EOVERFLOW;
    struct Samples {
        tunix_cpu_sample* rows;
        ~Samples() { free(rows); }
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
            __builtin_add_overflow(total.kernel_ns, sample.rows[i].times.kernel_ns, &total.kernel_ns) ||
            __builtin_add_overflow(total.irq_ns, sample.rows[i].times.irq_ns, &total.irq_ns) ||
            __builtin_add_overflow(total.idle_ns, sample.rows[i].times.idle_ns, &total.idle_ns))
            return EOVERFLOW;
    }
    if (key == TU_COMPAT_UPTIME)
        return append("%llu.%02llu %llu.%02llu\n",
                      (unsigned long long)(info.sampled_ns / 1000000000),
                      (unsigned long long)(info.sampled_ns / 10000000 % 100),
                      (unsigned long long)(total.idle_ns / 1000000000),
                      (unsigned long long)(total.idle_ns / 10000000 % 100))
                   ? 0
                   : EOVERFLOW;
    if (key != TU_COMPAT_STAT)
        return ENOTSUP;
    const auto line = [](const char* name, const tunix_cpu_times& time) {
        // USER_HZ=100 presentation. Unsupported nice/iowait/softirq/steal/guest
        // buckets are zero placeholders, not separately measured Linux counters.
        // Tunix attributes all IRQ work to irq and all user work to user.
        return append("%s %llu 0 %llu %llu 0 %llu 0 0 0 0\n", name,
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
        const int error = format(request.key);
        tunix_compat_reply reply{request.instance, request.request, uintptr_t(text),
                                 error ? 0 : used, -error,          0};
        if (tunix_compat_control(TU_COMPAT_REPLY, &reply) && errno != EINVAL && errno != EIO)
            return 1;
    }
    return 0;
}
