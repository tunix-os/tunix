// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "../../services/build_version.hpp"
#include <tunix/intel_display.h>
#include <tunix/service.h>
#include <tunix/capability.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <unistd.h>

namespace {
tunix_intel_display request(unsigned op) {
    tunix_intel_display result{};
    result.version = TUNIX_INTEL_DISPLAY_VERSION;
    result.size = sizeof(result);
    result.operation = op;
    return result;
}

#if TUNIX_INTEL_DISPLAY_TEST
bool qualify_surface(const tunix_intel_display& info) {
    const auto page_size = sysconf(_SC_PAGESIZE);
    if (page_size <= 0)
        return false;
    const auto page = uint64_t(page_size);
    auto surface = request(TU_INTEL_DISPLAY_BIND);
    surface.bytes = (info.bytes + page - 1) & ~(page - 1);
    if (!surface.bytes || ioctl(0, TUNIX_INTEL_DISPLAY_IOCTL, &surface))
        return false;

    // Exercise the driver's writable CPU alias across all pages. Firmware
    // continues to own the visible buffer while this binding is idle.
    auto* pixels = reinterpret_cast<volatile unsigned char*>(surface.address);
    for (uint64_t i = 0; i < surface.bytes; i += page)
        pixels[i] = 0x55;

    if (info.width) {
        for (uint32_t y = 0; y < info.height; ++y) {
            auto* row =
                reinterpret_cast<volatile uint32_t*>(surface.address + uint64_t(y) * info.pitch);
            for (uint32_t x = 0; x < info.width; ++x)
                row[x] = y < info.height / 2 ? 0x005030c0 : 0x0014a050;
        }
        auto arm = request(TU_INTEL_DISPLAY_ARM);
        arm.identity = surface.identity;
        if (ioctl(0, TUNIX_INTEL_DISPLAY_IOCTL, &arm))
            return false;
        const timespec visible{3, 0};
        nanosleep(&visible, nullptr);
        auto restore = request(TU_INTEL_DISPLAY_RESTORE);
        if (ioctl(0, TUNIX_INTEL_DISPLAY_IOCTL, &restore))
            return false;
    }
    auto release = request(TU_INTEL_DISPLAY_RELEASE);
    release.identity = surface.identity;
    if (ioctl(0, TUNIX_INTEL_DISPLAY_IOCTL, &release))
        return false;
    if (ioctl(0, TUNIX_INTEL_DISPLAY_IOCTL, &release) != -1 || errno != ENOENT)
        return false;
    auto invalid = request(TU_INTEL_DISPLAY_BIND);
    invalid.bytes = 1;
    if (ioctl(0, TUNIX_INTEL_DISPLAY_IOCTL, &invalid) != -1 || errno != EINVAL)
        return false;
    dprintf(
        1,
        "intel-gpu-drv: protected surface bound and retired bytes=%llu GGTT-offset=%llx refresh=%u mHz\n",
        static_cast<unsigned long long>(surface.bytes),
        static_cast<unsigned long long>(surface.offset), info.refresh_mhz);
    return true;
}
#endif
}

#include "sink.hpp"
#include "output.hpp"

extern "C" int main(int argc, char** argv) {
    if (tunix::service::report_version(argc, argv, "intel-gpu-drv"))
        return 0;
    if (argc != 3 || strcmp(argv[1], "--service-device") || tunix_service_role() != TU_ROLE_GPU)
        return 77;
    auto info = request(TU_INTEL_DISPLAY_INFO);
    if (ioctl(0, TUNIX_INTEL_DISPLAY_IOCTL, &info)) {
        dprintf(2, "intel-gpu-drv: grant discovery failed errno=%d\n", errno);
        return 1;
    }
#if TUNIX_INTEL_DISPLAY_TEST
    if (!qualify_surface(info)) {
        dprintf(2, "intel-gpu-drv: surface qualification failed errno=%d\n", errno);
        return 1;
    }
    if (info.width) {
        const auto malformed = [] {
            tunix_intel_edid r{TUNIX_INTEL_EDID_VERSION, sizeof(r), 256, 0, {}};
            return ioctl(0, TUNIX_INTEL_EDID_IOCTL, &r) == -1 && errno == EINVAL;
        };
        if (!malformed())
            return 1;
    }
#endif
    SinkCatalog sink;
    timespec probe_deadline{};
    const bool clock_available = !clock_gettime(CLOCK_MONOTONIC, &probe_deadline);
    ++probe_deadline.tv_sec;
    const bool probed = info.width && clock_available && sink.probe(0, &probe_deadline);
    if (probed)
        sink.qualify();
#if TUNIX_INTEL_DISPLAY_TEST
    if (probed)
        sink.report();
    else if (info.width)
        dprintf(2, "intel-gpu-drv: EDID unavailable errno=%d\n", errno);
#endif
    const auto provider = strtoull(argv[2], nullptr, 10);
    const int listener =
        info.width ? tunix_service_listen(3, "display", SOCK_SEQPACKET | SOCK_NONBLOCK, UINT32_MAX)
                   : -1;
    if (!provider || (info.width && listener < 0) || close(3) || tunix_cap_enter())
        return 1;
    const char ready = 1;
    if (write(5, &ready, 1) != 1)
        return 1;
    close(5);
    if (listener >= 0) {
        IntelOutput driver(info, provider, sink);
        _exit(driver.serve(listener) ? 0 : 1);
    }
    char stop;
    return read(4, &stop, 1) > 0 ? 1 : 0;
}
