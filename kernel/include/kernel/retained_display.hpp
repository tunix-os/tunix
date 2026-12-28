// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/service_device_identity.hpp>
#include <kernel/service_policy.hpp>
#include <tunix/abi.h>

namespace kernel::user {
struct Process;
}

namespace kernel::device {
/** An inherited display with its own ownership and retirement protocol.
 * Embed this record in boot-lifetime backend storage. The backend checks
 * availability under its lock and repeats that check when granting the FD. */
struct RetainedDisplay {
    service_instance::DeviceIdentity device{};

    using Status = long (*)(RetainedDisplay&);
    using Grant = long (*)(RetainedDisplay&, user::Process&);

    long grant(user::Process& owner) {
        return grant_(*this, owner);
    }

private:
    friend class RetainedDisplays;
    RetainedDisplay* next_{};
    const DevicePolicy* policy_{};
    char executable_[sizeof(service_policy::Launch::executable)]{};
    Status status_{};
    Grant grant_{};
};

/// Single-writer boot catalog. Entries and their order are immutable before
/// the first service launch. Mutable hardware state stays with each backend.
class RetainedDisplays {
    RetainedDisplay* first_{};
    RetainedDisplay* last_{};
    size_t count_{};

    static bool eligible(const RetainedDisplay& entry, const service_policy::Profile& profile) {
        if (profile.role != service_image::Role::gpu_driver)
            return false;
        for (size_t i = 0; i < profile.device_count; ++i)
            if (entry.policy_ == profile.devices[i].policy)
                return true;
        return false;
    }

public:
    /// Publish after firmware handoff has proved ownership of this requester.
    /// Reject duplicate catalog records even across distinct backend types.
    template <size_t N>
    bool add(RetainedDisplay& entry, const DevicePolicy& policy, const char (&path)[N],
             RetainedDisplay::Status status, RetainedDisplay::Grant grant) {
        static_assert(N <= sizeof(entry.executable_));
        if (!entry.device.valid() || entry.policy_ || !path[0] || path[N - 1] || !status ||
            !grant || find(entry.device))
            return false;
        entry.policy_ = &policy;
        entry.status_ = status;
        entry.grant_ = grant;
        __builtin_memcpy(entry.executable_, path, N);
        if (last_)
            last_->next_ = &entry;
        else
            first_ = &entry;
        last_ = &entry;
        ++count_;
        return true;
    }

    size_t count(const service_policy::Profile* profile = nullptr) const {
        if (!profile)
            return count_;
        size_t n = 0;
        for (auto* it = first_; it; it = it->next_)
            n += eligible(*it, *profile);
        return n;
    }

    RetainedDisplay* find(service_instance::DeviceIdentity id,
                          const service_policy::Profile* profile = nullptr) const {
        for (auto* it = first_; it; it = it->next_)
            if (it->device == id && (!profile || eligible(*it, *profile)))
                return it;
        return nullptr;
    }

    /// Match an exact restart, a one-based boot ordinal, or any available
    /// match when both are empty. Busy entries still occupy their ordinal.
    /// Invoke without the queue device catalog lock. Availability belongs
    /// to the individual display backend and may need its own lock.
    long select(const service_policy::Profile& profile, service_instance::DeviceIdentity& exact,
                service_policy::Launch& launch, unsigned ordinal) const {
        const bool indexed = ordinal != 0;
        if (indexed && !exact.empty())
            return -TU_EINVAL;
        long refusal = -TU_ENODEV;
        for (auto* it = first_; it; it = it->next_) {
            if (!eligible(*it, profile) || (ordinal && --ordinal))
                continue;
            if (!exact.empty() && exact != it->device)
                continue;
            if (auto error = it->status_(*it)) {
                if (indexed || !exact.empty())
                    return error;
                // Any busy candidate may become available later. Otherwise
                // retain the reason the first matching backend refused.
                if (error == -TU_EBUSY)
                    refusal = -TU_EAGAIN;
                else if (refusal == -TU_ENODEV)
                    refusal = error;
                continue;
            }
            exact = it->device;
            __builtin_memcpy(launch.executable, it->executable_, sizeof(launch.executable));
            launch.device_policy = it->policy_->id;
            return 0;
        }
        return refusal;
    }
};

extern RetainedDisplays retained_displays;
}
