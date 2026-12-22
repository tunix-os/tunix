// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <tunix/hardware_info.h>
#include <tunix/checked_copy.h>
#include <sys/sysctl.h>
#include <sys/sysinfo.h>
#include <errno.h>
#include <limits.h>
#include <string.h>

namespace {
int fail(int error) {
    errno = error;
    return -1;
}

bool cpu(unsigned kind, struct tunix_hardware_query& query) {
    query = {};
    query.version = TU_HARDWARE_VERSION;
    query.bytes = sizeof(query);
    query.kind = kind;
    if (tunix_hardware_query(&query))
        return false;
    if (query.status != TU_HARDWARE_COMPLETE || !query.total || query.total > INT_MAX ||
        !query.count) {
        errno = EAGAIN;
        return false;
    }
    return true;
}

// A userspace adapter preserves the syscall-like checked-pointer boundary.
// Short buffers receive a prefix and report bytes copied, as FreeBSD specifies.
int result(const void* data, size_t bytes, void* destination, size_t* length) {
    if (!length)
        return destination ? fail(EFAULT) : 0;
    size_t capacity = 0;
    if (destination && tunix_copy_checked(&capacity, length, sizeof(capacity)))
        return fail(EFAULT);
    const auto copied = !destination || capacity > bytes ? bytes : capacity;
    if (destination && tunix_copy_checked(destination, data, copied))
        return fail(EFAULT);
    if (tunix_copy_checked(length, &copied, sizeof(copied)))
        return fail(EFAULT);
    return destination && capacity < bytes ? fail(ENOMEM) : 0;
}
}

extern "C" int get_nprocs() {
    struct tunix_hardware_query query;
    return cpu(TU_HARDWARE_CPU, query) ? int(query.total) : -1;
}

extern "C" int sysctlbyname(const char* name, void* old, size_t* bytes, const void* value,
                            size_t value_bytes) {
    if (value || value_bytes)
        return fail(EPERM);
    char key[64];
    size_t n = 0;
    for (; n < sizeof(key); ++n) {
        if (!name || tunix_copy_checked(key + n, name + n, 1))
            return fail(EFAULT);
        if (!key[n])
            break;
    }
    if (n == sizeof(key))
        return fail(ENOENT);
    const bool count = !strcmp(key, "hw.ncpu"), model = !strcmp(key, "hw.model");
    const bool machine = !strcmp(key, "hw.machine") || !strcmp(key, "hw.machine_arch");
    const bool order = !strcmp(key, "hw.byteorder");
    if (!count && !model && !machine && !order)
        return fail(ENOENT);

    // Even fixed architecture responses pass the native authority gate. Loading
    // this library never grants a confined caller hardware-observation access.
    struct tunix_hardware_query query;
    if (!cpu(model ? TU_HARDWARE_CPU_DETAIL : TU_HARDWARE_CPU, query))
        return -1;
    if (machine) {
        constexpr char architecture[] = "amd64";
        return result(architecture, sizeof(architecture), old, bytes);
    }
    if (model) {
        const auto& detail = query.records.cpu_details[0];
        if (!(detail.valid & TU_CPU_BRAND_KNOWN))
            return fail(ENOTSUP);
        char brand[49];
        memcpy(brand, detail.brand, 48);
        brand[48] = 0;
        return result(brand, strlen(brand) + 1, old, bytes);
    }
    const int number = count ? int(query.total) : 1234;
    return result(&number, sizeof(number), old, bytes);
}
