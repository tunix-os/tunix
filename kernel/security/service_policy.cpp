// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/service_policy.hpp>
#include <kernel/edu_policy.hpp>
#include <kernel/audio_policy.hpp>
#include <kernel/nic_policy.hpp>
#include <kernel/virtio_gpu_policy.hpp>
#include <kernel/intel_display_policy.hpp>
#include <kernel/rtl8169_policy.hpp>
#include <tunix/internal/account_ids.hpp>

namespace kernel::service_policy {
namespace {
constexpr Role init_launches[]{Role::edu_driver, Role::nic_driver,     Role::terminal,
                               Role::input,      Role::compatibility,  Role::stream,
                               Role::network,    Role::users,          Role::storage,
                               Role::gpu_driver, Role::display_policy, Role::device_policy,
                               Role::audio,      Role::audio_driver,   Role::usb_audio_driver};
constexpr DeviceRule edu_devices[]{{&device::edu::policy, device::edu::policy.limits}};
constexpr DeviceRule audio_devices[]{
    {&device::audio::virtio_policy, device::audio::virtio_policy.limits},
    {&device::audio::ich6, device::audio::ich6.limits},
    {&device::audio::ich9, device::audio::ich9.limits}};
constexpr DeviceRule gpu_devices[]{
    {&device::gpu::virtio_policy, device::gpu::virtio_policy.limits},
    {&device::intel_display::policy, device::intel_display::policy.limits}};

constexpr Budget edu_budget{1, 8192, 1, 1, 0};
constexpr DeviceRule nic_devices[]{
    {&device::nic::policy, device::nic::policy.limits},
    {&device::nic::virtio_policy, device::nic::virtio_policy.limits},
    {&device::nic::rtl8169_policy, device::nic::rtl8169_policy.limits}};

template <size_t Count> constexpr Budget driver_budget(const DeviceRule (&devices)[Count]) {
    uint64_t bytes = 0;
    for (const auto& rule : devices)
        if (rule.limits.dma_bytes > bytes)
            bytes = rule.limits.dma_bytes;
    return {1, bytes, 1, 1, 0};
}

// The Unix principal is independent of the signed service role. In particular,
// the two privileged policy services run as root without sharing a role.
namespace id = tunix::accounts::core;
constexpr Role network_launches[]{Role::dns_https};
constexpr Launch launches[]{
    {Role::dns_https, id::doh, id::doh, 0077, "/sbin/doh-srv", "--service-bootstrap",
     "--service-provider", "dns-https", 0},
    {Role::usb_audio_driver, id::sound, id::sound, 0077, "/usr/libexec/drivers/usb-audio-drv",
     "--service-bootstrap", "--service-provider", "usb-audio", 0},
    {Role::audio_driver, id::sound, id::sound, 0077, "", "--service-bootstrap", "--service-device",
     "sound", 0},
    {Role::audio, id::audio, id::audio, 0077, "/sbin/audio-srv", "--service-bootstrap",
     "--service-provider", "audio", 0},
    {Role::device_policy, id::device, id::device, 0077, "/sbin/device-srv", "--service-bootstrap",
     "--service-provider", "devices", 0},
    {Role::display_policy, id::root, id::root, 0077, "/sbin/display-srv",
     "--service-display-policy", "--no-device", "display-policy", 0},
    {Role::gpu_driver, id::gpu, id::gpu, 0077, "", "--service-bootstrap", "--service-device",
     "display", 0},
    {Role::storage, id::storage, id::storage, 0077, "/sbin/storage-srv", "--service-bootstrap",
     "--service-provider", "storage", 0},
    {Role::users, id::root, id::root, 0077, "/sbin/user-srv", "--service-bootstrap",
     "--service-provider", "users", 0},
    {Role::network, id::network, id::network, 0077, "/sbin/network-srv", "--service-bootstrap",
     "--service-provider", "network", 0},
    {Role::stream, id::stream, id::stream, 0077, "/sbin/stream-srv", "--service-bootstrap",
     "--service-provider", "stream", 0},
    {Role::compatibility, id::compat, id::compat, 0077, "/sbin/compat-srv", "--service-bootstrap",
     "--service-provider", "compatibility", 0},
    {Role::input, id::input, id::input, 0077, "/sbin/input-srv", "--service-bootstrap",
     "--no-device", "input", 0},
    {Role::terminal, id::terminal, id::terminal, 0077, "/sbin/terminal-srv", "--service-bootstrap",
     "--no-device", "terminal", 0},
    {Role::edu_driver, id::edu, id::edu, 0077, "/usr/libexec/drivers/edu-drv",
     "--service-bootstrap", "--service-device", "edu", device::edu::policy.id},
#if TUNIX_RTL8169_DRIVER
    {Role::nic_driver, id::nic, id::nic, 0077, "/usr/libexec/drivers/rtl8169-drv",
     "--service-bootstrap", "--service-device", "ethernet", device::nic::rtl8169_policy.id},
#else
    {Role::nic_driver, id::nic, id::nic, 0077, "/usr/libexec/drivers/e1000e-drv",
     "--service-bootstrap", "--service-device", "ethernet", device::nic::policy.id},
#endif
};
constexpr Profile profiles[]{
    {Role::usb_audio_driver,
     service_image::policy_abi,
     1,
     {},
     {},
     nullptr,
     0,
     nullptr,
     0,
     nullptr,
     0},
    {Role::audio_driver, service_image::policy_abi, 1, driver_budget(audio_devices),
     driver_budget(audio_devices), nullptr, 0, audio_devices,
     sizeof(audio_devices) / sizeof(*audio_devices), nullptr, 0},
    {Role::audio, service_image::policy_abi, 1, {}, {}, nullptr, 0, nullptr, 0, nullptr, 0},
    // Inventory reconciliation only. PID 1 retains launches and private
    // connection directories. This role has no hardware or publication grant.
    {Role::device_policy, service_image::policy_abi, 1, {}, {}, nullptr, 0, nullptr, 0, nullptr, 0},
    {Role::display_policy,
     service_image::policy_abi,
     1,
     {},
     {},
     nullptr,
     0,
     nullptr,
     0,
     nullptr,
     0},
    {Role::gpu_driver, service_image::policy_abi, 1, driver_budget(gpu_devices),
     driver_budget(gpu_devices), nullptr, 0, gpu_devices,
     sizeof(gpu_devices) / sizeof(*gpu_devices), nullptr, 0},
    // No ambient UID0, MMIO/DMA, device, launch or mount authority. Disk grants
    // arrive explicitly from init; account authorization uses one delegated peer.
    {Role::storage, service_image::policy_abi, 1, {}, {}, nullptr, 0, nullptr, 0, nullptr, 0},
    // One privileged account writer. Root DAC/credential authority is explicit;
    // no device, raw-input, service-launch or filesystem-provider capabilities.
    {Role::users, service_image::policy_abi, 1, {}, {}, nullptr, 0, nullptr, 0, nullptr, 0},
    // Private child of one network provider. PID 1 cannot launch it in
    // isolation, and the child cannot publish or administer a network.
    {Role::dns_https, service_image::policy_abi, 2, {}, {}, nullptr, 0, nullptr, 0, nullptr, 0},
    {Role::network,
     service_image::policy_abi,
     2,
     {},
     {},
     network_launches,
     1,
     nullptr,
     0,
     nullptr,
     0},
    {Role::stream, service_image::policy_abi, 2, {}, {}, nullptr, 0, nullptr, 0, nullptr, 0},
    {Role::compatibility, service_image::policy_abi, 2, {}, {}, nullptr, 0, nullptr, 0, nullptr, 0},
    {Role::input, service_image::policy_abi, 1, {}, {}, nullptr, 0, nullptr, 0, nullptr, 0},
    {Role::terminal, service_image::policy_abi, 1, {}, {}, nullptr, 0, nullptr, 0, nullptr, 0},
    {Role::init,
     service_image::policy_abi,
     1,
     {},
     {},
     init_launches,
     sizeof(init_launches) / sizeof(init_launches[0]),
     nullptr,
     0,
     nullptr,
     0},
    {Role::edu_driver,
     service_image::policy_abi,
     2,
     edu_budget,
     {2, 16384, 2, 2, 0},
     nullptr,
     0,
     edu_devices,
     1,
     nullptr,
     0},
    {Role::nic_driver, service_image::policy_abi,
     1, // The live ledger derives the NIC instance count and total at boot.
     driver_budget(nic_devices), driver_budget(nic_devices), nullptr, 0, nic_devices,
     sizeof(nic_devices) / sizeof(*nic_devices), nullptr, 0},
};

bool known(Role role) {
    return uint32_t(role) >= 1 && uint32_t(role) <= service_image::role_count;
}

template <class T> bool span(const T* data, size_t count) {
    return bool(count) == bool(data);
}

bool name_valid(const char (&name)[64]) {
    for (size_t i = 0; i < sizeof(name); ++i) {
        if (!name[i]) {
            // Canonical names have zero padding, with no hidden suffix.
            for (size_t j = i + 1; j < sizeof(name); ++j) {
                if (name[j]) {
                    return false;
                }
            }
            return i != 0;
        }
        const char c = name[i];
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '.')) {
            return false;
        }
    }
    return false;
}

bool same_name(const EndpointRule& a, const EndpointRule& b) {
    for (size_t i = 0; i < sizeof(a.name); ++i) {
        if (a.name[i] != b.name[i]) {
            return false;
        }
    }
    return true;
}

bool valid_endpoint(const EndpointRule& rule) {
    return name_valid(rule.name) && rule.protocol_version && rule.rights &&
           !(rule.rights & ~(publish | connect));
}

bool valid_profile(const Profile& profile) {
    if (!known(profile.role) || profile.abi != service_image::policy_abi || !profile.instances ||
        !span(profile.launches, profile.launch_count) ||
        !span(profile.devices, profile.device_count) ||
        !span(profile.endpoints, profile.endpoint_count) ||
        !fits({}, profile.per_instance, profile.total)) {
        return false;
    }
    for (size_t i = 0; i < profile.launch_count; ++i) {
        const auto role = profile.launches[i];
        // Init is kernel-boot-only. Launch is a target-specific request to the
        // kernel, never authority to supply an arbitrary image or grant bundle.
        if (!known(role) || role == Role::init || role == profile.role) {
            return false;
        }
        for (size_t j = 0; j < i; ++j) {
            if (profile.launches[j] == role) {
                return false;
            }
        }
    }
    if (!profile.device_count && (profile.total.device_grants || profile.total.dma_bytes ||
                                  profile.total.dma_objects || profile.total.irq_routes)) {
        return false;
    }
    for (size_t i = 0; i < profile.device_count; ++i) {
        const auto& rule = profile.devices[i];
        if (!rule.policy || !device::valid_policy(*rule.policy) ||
            !device::within(rule.limits, rule.policy->limits) ||
            !fits({},
                  {1, rule.limits.dma_bytes, rule.limits.dma_objects, rule.limits.irq_routes, 0},
                  profile.per_instance)) {
            return false;
        }
        for (size_t j = 0; j < i; ++j) {
            if (profile.devices[j].policy->id == rule.policy->id) {
                return false;
            }
        }
    }
    size_t publications = 0;
    for (size_t i = 0; i < profile.endpoint_count; ++i) {
        const auto& rule = profile.endpoints[i];
        if (!valid_endpoint(rule)) {
            return false;
        }
        if (rule.rights & publish) {
            ++publications;
        }
        for (size_t j = 0; j < i; ++j) {
            if (same_name(profile.endpoints[j], rule)) {
                return false;
            }
        }
    }
    // One protected listener per exact name, owned by a single live instance.
    // Multi-instance roles use private scopes until explicitly designed otherwise.
    return publications ? profile.instances == 1 && profile.per_instance.publications &&
                              profile.total.publications <= publications
                        : profile.total.publications == 0;
}
}

bool fits(const Budget& used, const Budget& addition, const Budget& ceiling) {
    const auto fits_one = [](uint64_t used, uint64_t addition, uint64_t ceiling) {
        return used <= ceiling && addition <= ceiling - used;
    };
    return fits_one(used.device_grants, addition.device_grants, ceiling.device_grants) &&
           fits_one(used.dma_bytes, addition.dma_bytes, ceiling.dma_bytes) &&
           fits_one(used.dma_objects, addition.dma_objects, ceiling.dma_objects) &&
           fits_one(used.irq_routes, addition.irq_routes, ceiling.irq_routes) &&
           fits_one(used.publications, addition.publications, ceiling.publications);
}

bool instance_fits(uint32_t retained, const Profile& profile) {
    return valid_profile(profile) && retained < profile.instances;
}

bool valid_registry(const Profile* entries, size_t count) {
    // Each entry describes one distinct authenticated role.
    if (!entries || !count || count > service_image::role_count) {
        return false;
    }
    // Complete local validation precedes cross-table pointer traversal.
    for (size_t i = 0; i < count; ++i) {
        if (!valid_profile(entries[i])) {
            return false;
        }
        for (size_t j = 0; j < i; ++j) {
            if (entries[i].role == entries[j].role) {
                return false;
            }
        }
    }
    for (size_t i = 0; i < count; ++i) {
        const auto& profile = entries[i];
        for (size_t launch = 0; launch < profile.launch_count; ++launch) {
            bool found = false;
            for (size_t j = 0; j < count; ++j) {
                found |= entries[j].role == profile.launches[launch];
            }
            if (!found) {
                return false;
            }
        }
        for (size_t d = 0; d < profile.device_count; ++d) {
            for (size_t j = 0; j < count; ++j) {
                for (size_t other = 0; other < entries[j].device_count; ++other) {
                    const auto* a = profile.devices[d].policy;
                    const auto* b = entries[j].devices[other].policy;
                    // A policy ID has exactly one canonical reviewed definition.
                    if (a->id == b->id && a != b) {
                        return false;
                    }
                }
            }
        }
        for (size_t e = 0; e < profile.endpoint_count; ++e) {
            const auto& rule = profile.endpoints[e];
            size_t publishers = 0;
            for (size_t j = 0; j < count; ++j) {
                for (size_t other = 0; other < entries[j].endpoint_count; ++other) {
                    const auto& candidate = entries[j].endpoints[other];
                    if (same_name(candidate, rule) && (candidate.rights & publish)) {
                        if (candidate.protocol_version != rule.protocol_version) {
                            return false;
                        }
                        ++publishers;
                    }
                }
            }
            if (publishers != 1) {
                return false;
            }
        }
    }
    return true;
}

static bool check_launch(const Profile&, const Launch&, bool registration);

bool validate_compiled() {
    if (!valid_registry(profiles, sizeof(profiles) / sizeof(profiles[0]))) {
        return false;
    }
    for (size_t i = 0; i < sizeof(launches) / sizeof(launches[0]); ++i) {
        const auto* profile = lookup(launches[i].role);
        if (!profile || !check_launch(*profile, launches[i], true)) {
            return false;
        }
        for (size_t j = 0; j < i; ++j) {
            if (launches[j].role == launches[i].role) {
                return false;
            }
        }
    }
    for (const auto& profile : profiles) {
        for (size_t i = 0; i < profile.launch_count; ++i) {
            if (!launch(profile.launches[i])) {
                return false;
            }
        }
    }
    return true;
}

static bool check_launch(const Profile& profile, const Launch& entry, bool registration) {
    const auto text = [](const char* value, size_t bytes) {
        if (!value[0]) {
            return false;
        }
        bool ended = false;
        for (size_t i = 0; i < bytes; ++i) {
            if (!value[i]) {
                ended = true;
            } else if (ended || value[i] < 0x21 || value[i] > 0x7e) {
                return false;
            }
        }
        return ended;
    };
    EndpointRule endpoint{};
    for (size_t i = 0; i < sizeof(endpoint.name); ++i) {
        endpoint.name[i] = entry.endpoint[i];
    }
    const bool account_owner = profile.role == Role::users || profile.role == Role::display_policy;
    // A device-selected registration carries credentials and endpoint policy. The
    // discovered device supplies the executable and device rule before launch.
    const bool unresolved =
        registration && profile.device_count && !entry.device_policy && !entry.executable[0];
    if (!valid_profile(profile) || entry.role != profile.role || entry.role == Role::init ||
        entry.uid >= tunix::accounts::system_min || entry.gid >= tunix::accounts::system_min ||
        (account_owner ? (entry.uid || entry.gid) : (!entry.uid || !entry.gid)) ||
        (entry.umask & ~0777u) ||
        (!unresolved &&
         (entry.executable[0] != '/' || !text(entry.executable, sizeof(entry.executable)))) ||
        !text(entry.bootstrap, sizeof(entry.bootstrap)) ||
        !text(entry.device_entry, sizeof(entry.device_entry)) || !name_valid(endpoint.name)) {
        return false;
    }
    if (unresolved)
        return profile.device_count > 0;
    // Software services have no device policy or device entry authority.
    if (!entry.device_policy)
        return !profile.device_count &&
               (profile.role == Role::terminal || profile.role == Role::input ||
                profile.role == Role::compatibility || profile.role == Role::stream ||
                profile.role == Role::network || profile.role == Role::users ||
                profile.role == Role::storage || profile.role == Role::display_policy ||
                profile.role == Role::device_policy || profile.role == Role::audio ||
                profile.role == Role::usb_audio_driver || profile.role == Role::dns_https);
    for (size_t i = 0; i < profile.device_count; ++i) {
        if (profile.devices[i].policy->id == entry.device_policy) {
            return true;
        }
    }
    return false;
}

bool valid_launch(const Profile& profile, const Launch& entry) {
    return check_launch(profile, entry, false);
}

const Launch* launch(Role role) {
    for (const auto& entry : launches) {
        if (entry.role == role) {
            return &entry;
        }
    }
    return nullptr;
}

const Profile* lookup(Role role) {
    for (const auto& profile : profiles) {
        if (profile.role == role) {
            return &profile;
        }
    }
    return nullptr;
}

bool may_launch(const Profile& profile, Role target) {
    if (valid_profile(profile)) {
        for (size_t i = 0; i < profile.launch_count; ++i) {
            if (profile.launches[i] == target) {
                return true;
            }
        }
    }
    return false;
}

const DeviceRule* eligible_device(const Profile& profile, uint64_t id,
                                  const device::DeviceLimits& requested) {
    if (valid_profile(profile)) {
        for (size_t i = 0; i < profile.device_count; ++i) {
            const auto& rule = profile.devices[i];
            if (rule.policy->id == id && device::within(requested, rule.limits)) {
                return &rule;
            }
        }
    }
    return nullptr;
}

bool may_use_endpoint(const Profile& profile, const EndpointRule& requested) {
    if (valid_profile(profile) && valid_endpoint(requested)) {
        for (size_t i = 0; i < profile.endpoint_count; ++i) {
            const auto& rule = profile.endpoints[i];
            if (same_name(rule, requested) && rule.protocol_version == requested.protocol_version &&
                !(requested.rights & ~rule.rights)) {
                return true;
            }
        }
    }
    return false;
}
}
