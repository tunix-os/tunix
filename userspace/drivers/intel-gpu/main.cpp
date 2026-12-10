#include "../../services/build_version.hpp"
#include <tunix/intel_display.h>
#include <tunix/service.h>
#include <tunix/capability.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

namespace {
tunix_intel_display request(unsigned op) {
    return {TUNIX_INTEL_DISPLAY_VERSION, sizeof(tunix_intel_display), op, 0, 0, 0, 0, 0};
}

#if TUNIX_INTEL_DISPLAY_TEST
bool qualify_surface(const tunix_intel_display& info) {
    const auto page_size = sysconf(_SC_PAGESIZE);
    if (page_size <= 0) return false;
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
    dprintf(1, "intel-gpu-drv: protected surface bound and retired bytes=%llu GGTT-offset=%llx\n",
            static_cast<unsigned long long>(surface.bytes),
            static_cast<unsigned long long>(surface.offset));
    return true;
}
#endif
}

extern "C" int main(int argc, char** argv) {
    if (tunix::service::report_version(argc, argv, "intel-gpu-drv"))
        return 0;
    if (argc != 3 || strcmp(argv[1], "--service-device") || tunix_service_role() != TU_ROLE_GPU)
        return 77;
    auto info = request(TU_INTEL_DISPLAY_INFO);
    if (close(3) || tunix_cap_enter() || ioctl(0, TUNIX_INTEL_DISPLAY_IOCTL, &info)) {
        dprintf(2, "intel-gpu-drv: grant discovery failed errno=%d\n", errno);
        return 1;
    }
#if TUNIX_INTEL_DISPLAY_TEST
    if (!qualify_surface(info)) {
        dprintf(2, "intel-gpu-drv: surface qualification failed errno=%d\n", errno);
        return 1;
    }
#endif
    const char ready = 1;
    if (write(5, &ready, 1) != 1)
        return 1;
    close(5);
    char stop;
    return read(4, &stop, 1) > 0 ? 1 : 0;
}
