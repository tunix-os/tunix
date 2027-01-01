// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/service_image.hpp>
extern "C" const uint8_t tunix_rtl8169_elf_start[], tunix_rtl8169_elf_end[],
    tunix_rtl8169_record_start[], tunix_rtl8169_record_end[];

#if TUNIX_ROOT_DISK
extern "C" const uint8_t tunix_doh_start[], tunix_doh_end[], tunix_doh_record_start[],
    tunix_doh_record_end[];
#endif
#include <kernel/audio_policy.hpp>
extern "C" const uint8_t tunix_usb_audio_start[], tunix_usb_audio_end[],
    tunix_usb_audio_record_start[], tunix_usb_audio_record_end[];
extern "C" const uint8_t tunix_hda_start[], tunix_hda_end[], tunix_hda_record_start[],
    tunix_hda_record_end[];
extern "C" const uint8_t tunix_sound_start[], tunix_sound_end[], tunix_sound_record_start[],
    tunix_sound_record_end[];
extern "C" const uint8_t tunix_virtio_net_elf_start[], tunix_virtio_net_elf_end[],
    tunix_virtio_net_record_start[], tunix_virtio_net_record_end[];

#include <kernel/console.hpp>
#include <kernel/driver_contract.hpp>
#include <kernel/service_policy.hpp>
#include <kernel/edu_policy.hpp>
#include <kernel/nic_policy.hpp>
#include <kernel/rtl8169_policy.hpp>
#include <kernel/virtio_gpu_policy.hpp>
#include <kernel/intel_display_policy.hpp>

extern "C" {
extern const uint8_t tunix_intel_gpu_start[], tunix_intel_gpu_end[];
extern const uint8_t tunix_intel_gpu_record_start[], tunix_intel_gpu_record_end[];
extern const uint8_t tunix_display_policy_start[], tunix_display_policy_end[];
extern const uint8_t tunix_device_policy_start[], tunix_device_policy_end[];
extern const uint8_t tunix_device_policy_record_start[], tunix_device_policy_record_end[];
extern const uint8_t tunix_service_display_policy_record_start[],
    tunix_service_display_policy_record_end[];
extern const uint8_t tunix_storage_start[], tunix_storage_end[];
extern const uint8_t tunix_gpu_start[], tunix_gpu_end[];
extern const uint8_t tunix_service_storage_record_start[], tunix_service_storage_record_end[];
extern const uint8_t tunix_service_gpu_record_start[], tunix_service_gpu_record_end[];
extern const uint8_t tunix_user_start[], tunix_user_end[];
extern const uint8_t tunix_service_user_record_start[], tunix_service_user_record_end[];
extern const uint8_t tunix_network_start[], tunix_network_end[];
extern const uint8_t tunix_service_network_record_start[], tunix_service_network_record_end[];
extern const uint8_t tunix_audio_start[], tunix_audio_end[];
extern const uint8_t tunix_service_audio_record_start[], tunix_service_audio_record_end[];
extern const uint8_t tunix_stream_start[], tunix_stream_end[];
extern const uint8_t tunix_service_stream_record_start[], tunix_service_stream_record_end[];
extern const uint8_t tunix_compat_start[], tunix_compat_end[];
extern const uint8_t tunix_service_compat_record_start[], tunix_service_compat_record_end[];
extern const uint8_t tunix_input_start[], tunix_input_end[];
extern const uint8_t tunix_service_input_record_start[], tunix_service_input_record_end[];
extern const uint8_t tunix_terminal_start[], tunix_terminal_end[];
extern const uint8_t tunix_service_terminal_record_start[], tunix_service_terminal_record_end[];
extern const uint8_t tunix_init_start[], tunix_init_end[];
extern const uint8_t tunix_nic_driver_start[], tunix_nic_driver_end[];
extern const uint8_t tunix_service_nic_record_start[], tunix_service_nic_record_end[];
extern const uint8_t tunix_edu_driver_start[], tunix_edu_driver_end[];
extern const uint8_t tunix_service_trust_start[], tunix_service_trust_end[];
extern const uint8_t tunix_service_init_record_start[], tunix_service_init_record_end[];
extern const uint8_t tunix_service_edu_record_start[], tunix_service_edu_record_end[];
}

namespace kernel::service_image {
namespace {
struct Entry {
    const uint8_t *image, *end, *record, *record_end;
    Role role;
    const device::DevicePolicy* device_policy = nullptr;
};

const Entry entries[] = {
#if TUNIX_ROOT_DISK
    {tunix_doh_start, tunix_doh_end, tunix_doh_record_start, tunix_doh_record_end, Role::dns_https},
#endif
    {tunix_usb_audio_start, tunix_usb_audio_end, tunix_usb_audio_record_start,
     tunix_usb_audio_record_end, Role::usb_audio_driver},
    {tunix_hda_start, tunix_hda_end, tunix_hda_record_start, tunix_hda_record_end,
     Role::audio_driver, &device::audio::ich6},
    {tunix_hda_start, tunix_hda_end, tunix_hda_record_start, tunix_hda_record_end,
     Role::audio_driver, &device::audio::ich9},
    {tunix_sound_start, tunix_sound_end, tunix_sound_record_start, tunix_sound_record_end,
     Role::audio_driver, &device::audio::virtio_policy},
    {tunix_audio_start, tunix_audio_end, tunix_service_audio_record_start,
     tunix_service_audio_record_end, Role::audio},
    {tunix_intel_gpu_start, tunix_intel_gpu_end, tunix_intel_gpu_record_start,
     tunix_intel_gpu_record_end, Role::gpu_driver, &device::intel_display::policy},
    {tunix_device_policy_start, tunix_device_policy_end, tunix_device_policy_record_start,
     tunix_device_policy_record_end, Role::device_policy},
    {tunix_display_policy_start, tunix_display_policy_end,
     tunix_service_display_policy_record_start, tunix_service_display_policy_record_end,
     Role::display_policy},
#if !TUNIX_DISPLAY_DISK_ONLY_TEST
    {tunix_gpu_start, tunix_gpu_end, tunix_service_gpu_record_start, tunix_service_gpu_record_end,
     Role::gpu_driver, &device::gpu::virtio_policy},
#endif
    {tunix_virtio_net_elf_start, tunix_virtio_net_elf_end, tunix_virtio_net_record_start,
     tunix_virtio_net_record_end, Role::nic_driver, &device::nic::virtio_policy},
    {tunix_rtl8169_elf_start, tunix_rtl8169_elf_end, tunix_rtl8169_record_start,
     tunix_rtl8169_record_end, Role::nic_driver, &device::nic::rtl8169_policy},
    {tunix_storage_start, tunix_storage_end, tunix_service_storage_record_start,
     tunix_service_storage_record_end, Role::storage},
    {tunix_user_start, tunix_user_end, tunix_service_user_record_start,
     tunix_service_user_record_end, Role::users},
    {tunix_network_start, tunix_network_end, tunix_service_network_record_start,
     tunix_service_network_record_end, Role::network},
    {tunix_stream_start, tunix_stream_end, tunix_service_stream_record_start,
     tunix_service_stream_record_end, Role::stream},
    {tunix_compat_start, tunix_compat_end, tunix_service_compat_record_start,
     tunix_service_compat_record_end, Role::compatibility},
    {tunix_input_start, tunix_input_end, tunix_service_input_record_start,
     tunix_service_input_record_end, Role::input},
    {tunix_terminal_start, tunix_terminal_end, tunix_service_terminal_record_start,
     tunix_service_terminal_record_end, Role::terminal},
    {tunix_init_start, tunix_init_end, tunix_service_init_record_start,
     tunix_service_init_record_end, Role::init},
    {tunix_edu_driver_start, tunix_edu_driver_end, tunix_service_edu_record_start,
     tunix_service_edu_record_end, Role::edu_driver, &device::edu::policy},
    {tunix_nic_driver_start, tunix_nic_driver_end, tunix_service_nic_record_start,
     tunix_service_nic_record_end, Role::nic_driver, &device::nic::policy},
};
#include "catalog.inc"

bool compatible(const Entry& entry) {
    const auto* sdk = entry.device_policy                    ? entry.device_policy->sdk
                      : entry.role == Role::usb_audio_driver ? "usb-audio"
                                                             : nullptr;
    if (!sdk)
        return true;
    for (const auto& contract : contracts)
        if (contract_named(contract.name, sdk))
            return matches_contract(entry.image, entry.end - entry.image, contract.bytes,
                                    contract.size);
    return false;
}

bool ready = false;
}

bool initialize() {
    if (__atomic_load_n(&ready, __ATOMIC_ACQUIRE)) {
        return true;
    }
    // Single boot owner. Every pointer refers to permanent supervisor read-only
    // backing; later lookups never trust a pathname or mutable verification cache.
    if (!service_policy::validate_compiled()) {
        console::write("service-policy: rejected compiled profiles\n");
        return false;
    }
    for (const auto& entry : entries) {
        if (!service_policy::lookup(entry.role)) {
            console::write("service-policy: missing authenticated image role\n");
            return false;
        }
        const auto error = verify(entry.image, entry.end - entry.image, entry.record,
                                  entry.record_end - entry.record, tunix_service_trust_start,
                                  tunix_service_trust_end - tunix_service_trust_start, entry.role);
        if (error != Error::none) {
            console::printf("service-image: rejected role=%u reason=%u\n", uint64_t(entry.role),
                            uint64_t(error));
            return false;
        }
        if (!compatible(entry)) {
            console::printf("driver: incompatible embedded contract role=%u\n",
                            uint64_t(entry.role));
            return false;
        }
    }
    console::write("service-policy: compiled ceilings validated\n");
    __atomic_store_n(&ready, true, __ATOMIC_RELEASE);
    console::write("service-image: Ed25519/SHA-512 verified init and edu-drv; identity only\n");
    console::write("service-image: Ed25519/SHA-512 verified NIC drivers; identity only\n");
    console::write("service-image: Ed25519/SHA-512 verified terminal-srv; identity only\n");
    console::write("service-image: Ed25519/SHA-512 verified input-srv; identity only\n");
    console::write(
        "service-image: Ed25519/SHA-512 verified compatibility and stream services; identity only\n");
    console::write("service-image: Ed25519/SHA-512 verified network-srv; identity only\n");
    return true;
}

bool identify(const uint8_t* image, size_t bytes, Role& role) {
    role = Role::none;
    if (!__atomic_load_n(&ready, __ATOMIC_ACQUIRE)) {
        return false;
    }
    for (const auto& entry : entries) {
        if (image == entry.image) {
            if (bytes != size_t(entry.end - entry.image)) {
                return false;
            }
            role = entry.role;
            return true;
        }
    }
    return true; // Unsigned application, not an authenticated service image.
}

bool backing(Role role, const uint8_t*& image, size_t& bytes, uint64_t policy) {
    image = nullptr;
    bytes = 0;
    if (!__atomic_load_n(&ready, __ATOMIC_ACQUIRE)) {
        return false;
    }
    for (const auto& entry : entries) {
        if (entry.role == role && (entry.device_policy ? entry.device_policy->id : 0) == policy) {
            image = entry.image;
            bytes = entry.end - entry.image;
            return true;
        }
    }
    return false;
}
}
