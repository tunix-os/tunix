// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include "database.hpp"
#include <sys/types.h>

namespace service::users {
/** Single-writer persistent account store. The compiled user role admits one
 * live writer; callers serialize operations, and never use caller-selected paths.
 * A private canonical snapshot is authoritative. Conventional passwd/group/
 * shadow files are recoverable projections, not independent authentication inputs
 * after initial import. Reopen/replay repairs interrupted projection updates.
 */
class Store {
public:
    enum class Commit { unchanged, complete, repair_required };
    Store() = default;
    ~Store();
    Store(const Store&) = delete;
    Store& operator=(const Store&) = delete;

    /** Pin trusted directory descriptors. owner is fixed to zero in production;
     * host tests supply their own UID for an isolated temporary directory. */
    int open(const char* etc, uid_t owner = 0);
    /** Load canonical state, or import existing conventional records once.
     * Missing shadow entries remain locked; no default password is synthesized. */
    int load(Database&);
    /** Persist candidate revision, then publish projections. On repair_required
     * the canonical commit happened: adopt the candidate and repair; never replay
     * an administrative mutation merely because projection I/O failed. */
    Commit commit(const Database&, int& error);
    int project(const Database&);
    /** Marker exists only on deliberately provisioned fresh images. */
    int needs_setup(); // 1 required, 0 not required, negative errno.
    int finish_setup();
    int autologin(); // 1 explicit root autologin, 0 authenticated, negative errno.
    /** Prepare a root-owned default home, then hand it over only after its
     * account is committed. Pending-home recovery never traverses user-owned
     * directories as root or gives an existing home to a newly reused ID. */
    int prepare_home(const Account&);
    int recover_home(const Database&);

private:
    int etc_ = -1, private_ = -1;
    uid_t owner_ = 0;
    int import(Database&);
    int canonical(Database&);
    int source(int directory, const char* name, bool secret);
    int output(int directory, const char* name, mode_t mode, const Database&, unsigned kind);
};
}
