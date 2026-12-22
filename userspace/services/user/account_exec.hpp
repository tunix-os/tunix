// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <tunix/account_exec.h>
#include <tunix/login.h>
#include <tunix/service_peer.h>

namespace service::users {
struct Decision;

/** Compare the kernel's live foreground and image to both connection stamps.
 * A zero serial is a timestamp operation. No client-supplied PID or UID. */
int review_account_exec(const tunix_login_peer&, const tunix_service_peer&, uint64_t serial,
                        tunix_account_review&);

/** Publish one checked decision under the account writer gate. The kernel
 * copies every group before replying. On failure no client receives a grant. */
int approve_account_exec(const tunix_account_review&, const Decision&);

/** Best-effort numeric decision record. Call after releasing the writer gate. */
void audit_account_exec(const tunix_account_review&, unsigned flags, const tunix_user_reply&);
}
