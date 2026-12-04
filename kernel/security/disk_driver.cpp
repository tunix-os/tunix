#include <kernel/disk_driver.hpp>
#include <kernel/driver_contract.hpp>
#include <kernel/vfs.hpp>
#include <tunix/crypto/sha256.hpp>
#include <monocypher-ed25519.h>

extern "C" const uint8_t tunix_driver_trust_start[];

namespace kernel::disk_driver {
namespace {
#include "catalog.inc"
constexpr char digits[] = "0123456789abcdef";

void hex(char* dst, const uint8_t* src, size_t n) {
    for (size_t i = 0; i < n; ++i) {
        dst[i * 2] = digits[src[i] >> 4];
        dst[i * 2 + 1] = digits[src[i] & 15];
    }
}

bool equal(const void* a, const void* b, size_t n) {
    auto x = static_cast<const uint8_t*>(a), y = static_cast<const uint8_t*>(b);
    while (n--)
        if (*x++ != *y++)
            return false;
    return true;
}

bool word(const uint8_t*& p, const uint8_t* end, const char* text) {
    while (*text)
        if (p == end || *p++ != *text++)
            return false;
    return p != end && *p++ == '\n';
}

bool identifier(const uint8_t* p, size_t n) {
    if (n <= 4 || !equal(p + n - 4, "-drv", 4))
        return false;
    for (size_t i = 0; i < n; ++i)
        if (!(p[i] >= 'a' && p[i] <= 'z') && !(p[i] >= '0' && p[i] <= '9') && p[i] != '-')
            return false;
    return true;
}
}

// A missing default record denotes a legacy or embedded installation. Once
// an administrator selects a disk candidate, every missing component is fatal.
long Candidate::select(const vfs::Path& root, vfs::MountNamespace* space,
                       const device::DevicePolicy& policy, service_policy::Launch& launch) {
    using Role = service_image::Role;
    const char* cls = launch.role == Role::nic_driver   ? "nic"
                      : launch.role == Role::edu_driver ? "edu"
                      : launch.role == Role::gpu_driver ? "gpu"
                                                        : nullptr;
    if (!cls)
        return -TU_EINVAL;
    uint8_t ids[]{uint8_t(policy.vendor >> 8), uint8_t(policy.vendor), uint8_t(policy.device >> 8),
                  uint8_t(policy.device)};
    char pci[] = "0000:0000";
    hex(pci, ids, 2);
    hex(pci + 5, ids + 2, 2);
    char selection[] = "/etc/tunix/drivers/0000:0000";
    __builtin_memcpy(selection + sizeof(selection) - sizeof(pci), pci, sizeof(pci));
    vfs::Image config, record, elf;
    auto error = vfs::trusted_snapshot(root, space, selection, config, false);
    const bool explicit_choice = !error;
    constexpr char directory[] = "/usr/libexec/drivers/";
    if (explicit_choice) {
        if (config.size() == 9 && equal(config.data(), "embedded\n", 9))
            return 0;
        if (!config.size() || config.size() > sizeof(launch.executable) - sizeof(directory) + 1 ||
            config.data()[config.size() - 1] != '\n' ||
            !identifier(config.data(), config.size() - 1))
            return -TU_EINVAL;
        __builtin_memcpy(launch.executable, directory, sizeof(directory) - 1);
        __builtin_memcpy(launch.executable + sizeof(directory) - 1, config.data(),
                         config.size() - 1);
        launch.executable[sizeof(directory) + config.size() - 2] = 0;
    } else if (error != -TU_ENOENT)
        return error;
    char path[sizeof(launch.executable) + 8]{};
    size_t n = 0;
    while (launch.executable[n]) {
        path[n] = launch.executable[n];
        ++n;
    }
    __builtin_memcpy(path + n, ".record", 8);
    error = vfs::trusted_snapshot(root, space, path, record, false);
    if (error == -TU_ENOENT && !explicit_choice)
        return 0;
    if (error)
        return error;
    if (record.size() <= 108)
        return -TU_ENOEXEC;
    auto p = record.data(), key = p + record.size() - 108;
    if (!word(p, key, "TUNIX-DRIVER-1") ||
        !word(p, key, launch.executable + sizeof(directory) - 1) || !word(p, key, cls))
        return -TU_ENOEXEC;
    bool match = false;
    for (;;) {
        if (key - p < 10)
            return -TU_ENOEXEC;
        for (unsigned i = 0; i < 9; ++i) {
            bool digit = (p[i] >= '0' && p[i] <= '9') || (p[i] >= 'a' && p[i] <= 'f');
            if (i == 4 ? p[i] != ':' : !digit)
                return -TU_ENOEXEC;
        }
        match |= equal(p, pci, 9);
        p += 9;
        if (*p++ == '\n')
            break;
        if (p[-1] != ',')
            return -TU_ENOEXEC;
    }
    if (!match || key - p != 129 || p[128] != '\n')
        return -TU_ENODEV;
    if (!equal(key, tunix_driver_trust_start, 12))
        return -TU_EACCES;
    if (!equal(key, tunix_driver_trust_start, 44)) {
        tunix::crypto::Sha256 hash;
        uint8_t digest[32];
        hash.init();
        hash.update(key, 44);
        hash.finish(digest);
        char keypath[112] = "/etc/tunix/driver-keys/";
        size_t i = sizeof("/etc/tunix/driver-keys/") - 1;
        for (const char* c = cls; *c;)
            keypath[i++] = *c++;
        keypath[i++] = '/';
        hex(keypath + i, digest, 32);
        __builtin_memcpy(keypath + i + 64, ".der", 5);
        vfs::Image trusted;
        if (vfs::trusted_snapshot(root, space, keypath, trusted, false) || trusted.size() != 44 ||
            !equal(trusted.data(), key, 44))
            return -TU_EACCES;
    }
    if (crypto_ed25519_check(key + 44, key + 12, record.data(), key - record.data()))
        return -TU_EACCES;
    if ((error = vfs::trusted_snapshot(root, space, launch.executable, elf, true)))
        return error;
    uint8_t digest[64];
    char encoded[128];
    crypto_sha512(digest, elf.data(), elf.size());
    hex(encoded, digest, 64);
    if (!equal(encoded, p, 128))
        return -TU_EACCES;
    const auto matches = [&](const auto& descriptor) {
        return service_image::matches_contract(elf.data(), elf.size(), descriptor,
                                               sizeof(descriptor) - 1);
    };
    bool compatible = launch.role == Role::edu_driver ? matches(edu)
                      : launch.role == Role::gpu_driver
                          ? matches(gpu)
                          : matches(nic) || (policy.id == 2 && matches(e1000e)) ||
                                (policy.id == 3 && matches(virtio_net)) ||
                                (policy.id == 4 && matches(rtl8169));
    if (!compatible)
        return -TU_ENOEXEC;
    image_ = static_cast<vfs::Image&&>(elf);
    role_ = launch.role;
    return 0;
}
}
