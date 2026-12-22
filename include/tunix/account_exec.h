// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

/** @file
 * Local account switching, version 1. These operations extend TU_LOGIN_CONTROL.
 * A client prepares one immutable request for the signed account provider
 * to review. The sequence number identifies a request, never authority.
 * Only the preparing process can consume a decision, once, by secure exec.
 *
 * Pass a tunix_account_operation and a record pointer (zero for no record)
 * as the first two syscall arguments. Errors are negative errno values.
 * The separate user-srv exchange uses tunix_user_request and tunix_user_reply.
 * Only callers in thread context may use these operations. See @ref account_exec.
 */
#pragma once
#include <stdint.h>
#include <tunix/user_service.h>

#define TUNIX_ACCOUNT_EXEC_VERSION 1
#define TUNIX_ACCOUNT_PATH "/usr/bin:/bin:/usr/sbin:/sbin:/recovery/bin"

/** Additional tunix_user_request.operation values for local account switching.
 * Keep this extension opt-in so login and SSH clients depend only on the
 * common user-srv protocol. A successful reply cannot install credentials. */
enum tunix_account_service_operation {
    TU_USER_EXEC = 22,      ///< Authorize the prepared launch serial in request.revision.
    TU_USER_SUDO_CACHE = 23 ///< Manage sudo timestamps. request.revision must be zero.
};

/** Start without a password. Only a TU_USER_NEED_PASSWORD reply permits
 * prompting on the controlling terminal and answering on the same connection. */
enum tunix_sudo_flags {
    TU_USER_VERIFY = 1,        ///< Answer the preceding challenge.
    TU_USER_FORGET = 2,        ///< Invalidate this terminal's timestamp.
    TU_USER_FORGET_ALL = 4,    ///< Invalidate all timestamps for the invoking UID.
    TU_USER_LIST = 8,          ///< Query the invoking user's policy.
    TU_USER_NEED_PASSWORD = 16 ///< Reply flag requesting verification.
};

enum tunix_account_operation {
    TU_LOGIN_USERS = 3,   ///< Get a CLOEXEC connect-only account scope for this login.
    TU_LOGIN_PREPARE = 4, ///< Copy a tunix_account_request. Returns the positive request serial.
    TU_LOGIN_DISCARD = 5, ///< Cancel the caller's pending request, if any.
    TU_LOGIN_EXEC = 6,    ///< Attempt the approved exec. Even failure consumes approval.
    TU_LOGIN_REVIEW = 7,  ///< user-srv only. Return live foreground and request details.
    TU_LOGIN_APPROVE = 8, ///< user-srv only. Admit a reviewed launch once.
    TU_LOGIN_REVOKE = 9,  ///< user-srv only. Invalidate outstanding launches before account edits.
};

enum tunix_account_flags {
    TU_ACCOUNT_SHELL = 1, ///< Require the target's canonical shell.
    TU_ACCOUNT_LOGIN = 2, ///< Login shell and target home. Requires SHELL.
    TU_ACCOUNT_PTY = 4,   ///< Run the trusted PTY monitor on the target side.
};

/** A caller cannot select credentials or supply the target environment.
 * argv and environment are null-terminated pointer vectors subject to exec's
 * normal byte limits. Only terminal and locale hints are accepted in environment.
 * The PTY relay uses standard input as its private packet socket. */
struct tunix_account_request {
    uint32_t version, size;
    uint32_t purpose, flags;          ///< TU_USER_SU or TU_USER_SUDO and tunix_account_flags.
    uint64_t path, argv, environment; ///< Caller addresses. Copied at prepare.
    char name[33];                    ///< NUL-terminated, zero-padded local target account.
    uint8_t reserved[3];
    int32_t storage; ///< Optional existing connect-only storage directory or -1.
};

/** The account server copies process, image and pid from kernel-stamped peer
 * records. A zero serial queries only the terminal (sudo -v/-l/-k/-K).
 * session identifies one controlling-terminal attachment across foreground
 * job changes. foreground additionally binds a particular invocation. */
struct tunix_account_review {
    uint32_t version, size;
    uint64_t process, image, serial; ///< Process incarnation, exec epoch and request serial.
    int32_t pid;
    uint32_t uid;
    uint64_t login, terminal;     ///< Original login identity and current terminal device.
    uint64_t session, foreground; ///< Nonrecycled attachment and current job generation.
    uint64_t device, inode;       ///< Selected program for audit, never an executable handle.
    uint32_t purpose, flags;
    char name[33];
    uint8_t reserved[7];
};

/** The account server supplies the complete target vector from its canonical
 * revision. groups addresses group_count uint32_t values in the provider.
 * ESTALE means the request or foreground changed. No partial decision survives. */
struct tunix_account_approval {
    struct tunix_account_review review;
    uint32_t uid, gid, group_count, reserved;
    uint64_t groups;
    char home[257], shell[257];
};

#ifdef __cplusplus
static_assert(sizeof(tunix_account_request) == 80);
static_assert(sizeof(tunix_account_review) == 136);
static_assert(sizeof(tunix_account_approval) == 680);
#endif
