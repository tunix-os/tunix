// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <tunix/hardware_info.h>
#include <tunix/checked_copy.h>
#include <sys/sysctl.h>
#include <sys/sysinfo.h>
#include <assert.h>
#include <errno.h>
#include <string.h>
#include <stdio.h>

namespace {
int denied;
bool incomplete;
}

extern "C" size_t tunix_copy_checked(void* destination, const void* source, size_t bytes) {
    if (bytes && (uintptr_t(destination) < 4096 || uintptr_t(source) < 4096))
        return bytes;
    memcpy(destination, source, bytes);
    return 0;
}

extern "C" int tunix_hardware_query(struct tunix_hardware_query* query) {
    if (denied) {
        errno = denied;
        return -1;
    }
    assert(query->version == TU_HARDWARE_VERSION && query->bytes == sizeof(*query));
    query->status = incomplete ? TU_HARDWARE_PARTIAL : TU_HARDWARE_COMPLETE;
    query->total = 4;
    query->count = 4;
    if (query->kind == TU_HARDWARE_CPU_DETAIL) {
        query->records.cpu_details[0].valid = TU_CPU_BRAND_KNOWN;
        strcpy(query->records.cpu_details[0].brand, "Fixture CPU");
    }
    return 0;
}

int main() {
    errno = EBUSY;
    assert(get_nprocs() == 4 && errno == EBUSY);
    int number = 0;
    size_t size = sizeof(number);
    assert(!sysctlbyname("hw.ncpu", &number, &size, nullptr, 0) && number == 4 &&
           size == sizeof(number));
    assert(!sysctlbyname("hw.machine", nullptr, &size, nullptr, 0) && size == 6);
    char buffer[64]{};
    size = 3;
    assert(sysctlbyname("hw.machine", buffer, &size, nullptr, 0) == -1 && errno == ENOMEM &&
           size == 3 && !memcmp(buffer, "amd", 3));
    size = sizeof(buffer);
    assert(!sysctlbyname("hw.model", buffer, &size, nullptr, 0) && !strcmp(buffer, "Fixture CPU") &&
           size == 12);
    assert(!sysctlbyname("hw.ncpu", nullptr, nullptr, nullptr, 0));
    assert(sysctlbyname("hw.ncpu", &number, nullptr, nullptr, 0) == -1 && errno == EFAULT);
    assert(sysctlbyname("hw.ncpu", nullptr, &size, &number, sizeof(number)) == -1 &&
           errno == EPERM);
    assert(sysctlbyname("hw.physmem", nullptr, &size, nullptr, 0) == -1 && errno == ENOENT);
    assert(sysctlbyname(reinterpret_cast<const char*>(1), nullptr, &size, nullptr, 0) == -1 &&
           errno == EFAULT);
    assert(sysctlbyname("hw.ncpu", &number, reinterpret_cast<size_t*>(1), nullptr, 0) == -1 &&
           errno == EFAULT);
    incomplete = true;
    assert(get_nprocs() == -1 && errno == EAGAIN);
    incomplete = false;
    denied = EPERM;
    assert(get_nprocs() == -1 && errno == EPERM);
    assert(sysctlbyname("hw.machine", nullptr, &size, nullptr, 0) == -1 && errno == EPERM);
    puts("PASS: optional observation adapter sizes, prefixes, errors and authority");
}
