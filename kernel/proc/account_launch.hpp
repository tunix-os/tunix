// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include "user_internal.hpp"
#include "exec_arguments.hpp"

namespace kernel::user {
/** One prepare/approve/exec transaction, serialized by the requester's image
 * gate. No user pointers survive preparation. Approval is never inherited. */
struct AccountLaunch {
    explicit AccountLaunch(size_t limit) : args(limit) {}

    ~AccountLaunch();
    task_resource::Ticket charge;
    tunix_account_review peer{};
    security::Credentials target;
    uint64_t provider = 0, epoch = 0, until = 0;
    char path[TU_PATH_MAX]{};
    char home[257]{}, shell[257]{};
    vfs::Image image;
    vfs::Path entry, cwd;
    vfs::Descriptor stdio[3]{};
    Files* files = nullptr; ///< Private until successful exec.
    int storage = -1;
    Arguments args;

    bool current(Process&) const;
    long prepare_exec(Process&);
    long script(const vfs::Image&, char (&alias)[32]);
    long monitor(vfs::Image&);
};

/** Take the launch out of the process before the first fallible exec step.
 * Every return path releases it, including failed loading. */
struct LaunchAttempt {
    AccountLaunch* launch = nullptr;
    explicit LaunchAttempt(Process&, bool consume);
    ~LaunchAttempt();
};
}
