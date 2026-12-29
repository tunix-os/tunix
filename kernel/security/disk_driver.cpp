// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/disk_driver.hpp>
#include <kernel/device_tree.hpp>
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
                       const device::DevicePolicy& policy, service_policy::Launch& launch,
                       uint16_t vendor, uint16_t product, uint64_t pci_record) {
    uint8_t ids[]{uint8_t(vendor >> 8), uint8_t(vendor), uint8_t(product >> 8), uint8_t(product)};
    char pci[] = "0000:0000";
    hex(pci, ids, 2);
    hex(pci + 5, ids + 2, 2);
    return select_match(root, space, launch, pci, policy.sdk, policy.legacy_sdk, pci_record);
}

long Candidate::select_usb_audio(const vfs::Path& root, vfs::MountNamespace* space,
                                 service_policy::Launch& launch) {
    // The driver receives bounded isochronous interfaces, never a PCI BAR.
    return select_match(root, space, launch, "usb:01:02", "usb-audio", nullptr, 0);
}

long Candidate::select_match(const vfs::Path& root, vfs::MountNamespace* space,
                             service_policy::Launch& launch, const char* target, const char* sdk,
                             const char* legacy, uint64_t pci_record) {
    using Role = service_image::Role;
    const char* cls = launch.role == Role::usb_audio_driver ? "usb-audio"
                      : launch.role == Role::audio_driver   ? "audio"
                      : launch.role == Role::nic_driver     ? "nic"
                      : launch.role == Role::edu_driver     ? "edu"
                      : launch.role == Role::gpu_driver     ? "gpu"
                                                            : nullptr;
    if (!cls)
        return -TU_EINVAL;
    char selection[] = "/etc/tunix/drivers/0000:0000";
    __builtin_memcpy(selection + sizeof(selection) - 10, target, 10);
    vfs::Image config, record, elf;
    auto error = vfs::trusted_snapshot(root, space, selection, config, false);
    // Driverctl overrides are machine policy. Otherwise use the last complete
    // device-srv generation. Neither source can supply a path or bypass the
    // record, key, protocol and executable checks below.
    constexpr char directory[] = "/usr/libexec/drivers/";
    char preference[64]{};
    const uint8_t* choice = nullptr;
    size_t length = 0;
    if (!error) {
        if (config.size() == 9 && equal(config.data(), "embedded\n", 9))
            return 0;
        if (!config.size() || config.data()[config.size() - 1] != '\n')
            return -TU_EINVAL;
        choice = config.data();
        length = config.size() - 1;
    } else if (error != -TU_ENOENT)
        return error;
    else if (pci_record) {
        devtree::driver_choice(pci_record, preference);
        if (equal(preference, "off", 4))
            return -TU_ECANCELED;
        if (equal(preference, "embedded", 9))
            return 0;
        if (*preference) {
            choice = reinterpret_cast<const uint8_t*>(preference);
            while (length < sizeof(preference) && choice[length])
                ++length;
        }
    }
    if (choice) {
        if (length > sizeof(launch.executable) - sizeof(directory) || !identifier(choice, length))
            return -TU_EINVAL;
        __builtin_memset(launch.executable, 0, sizeof(launch.executable));
        __builtin_memcpy(launch.executable, directory, sizeof(directory) - 1);
        __builtin_memcpy(launch.executable + sizeof(directory) - 1, choice, length);
    }
    char path[sizeof(launch.executable) + 8]{};
    size_t n = 0;
    while (launch.executable[n]) {
        path[n] = launch.executable[n];
        ++n;
    }
    __builtin_memcpy(path + n, ".record", 8);
    error = vfs::trusted_snapshot(root, space, path, record, false);
    if (error == -TU_ENOENT && !choice)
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
    if (launch.role == Role::usb_audio_driver)
        match = word(p, key, target);
    else
        for (;;) {
            if (key - p < 10)
                return -TU_ENOEXEC;
            for (unsigned i = 0; i < 9; ++i) {
                bool digit = (p[i] >= '0' && p[i] <= '9') || (p[i] >= 'a' && p[i] <= 'f');
                if (i == 4 ? p[i] != ':' : !digit)
                    return -TU_ENOEXEC;
            }
            match |= equal(p, target, 9);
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
    bool compatible = false;
    for (const auto& contract : contracts) {
        if (service_image::contract_named(contract.name, sdk) ||
            service_image::contract_named(contract.name, legacy)) {
            compatible = service_image::matches_contract(elf.data(), elf.size(), contract.bytes,
                                                         contract.size);
            if (compatible)
                break;
        }
    }
    if (!compatible)
        return -TU_ENOEXEC;
    image_ = static_cast<vfs::Image&&>(elf);
    role_ = launch.role;
    return 0;
}
}
