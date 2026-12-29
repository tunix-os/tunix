// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/service_policy.hpp>
#include <kernel/vfs_image.hpp>

namespace kernel::vfs {
struct MountNamespace;
}

namespace kernel::disk_driver {
// Only admission can populate the executable. The loader receives the same
// owning Image, including when an installed package is concurrently replaced.
class Candidate {
    vfs::Image image_;
    service_image::Role role_{};

    long select_match(const vfs::Path&, vfs::MountNamespace*, service_policy::Launch&,
                      const char* target, const char* sdk, const char* legacy, uint64_t record);

public:
    long select_usb_audio(const vfs::Path&, vfs::MountNamespace*, service_policy::Launch&);
    long select(const vfs::Path&, vfs::MountNamespace*, const device::DevicePolicy&,
                service_policy::Launch&, uint16_t vendor, uint16_t product, uint64_t record);

    const vfs::Image& image() const {
        return image_;
    }

    bool authenticates(const vfs::Image& source, service_image::Role role) const {
        return role != service_image::Role::none && role == role_ && &source == &image_;
    }
};
}
