// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

/** @file
 * Native account-service control records. Setup uses a private connection
 * directory and kernel-stamped peer/login identity. Request fields never grant
 * credentials. No hashes, reusable authentication tokens or secret logging.
 * Low-frequency control RPC is intentionally copied; terminal data stays on its
 * existing shared-memory path. All records are exact-size version 1 packets.
 */
#pragma once
#include <stdint.h>
#define TUNIX_USER_VERSION 1
#define TUNIX_USER_GROUPS 16
#define TUNIX_USER_PASSWORD 512

/** Request a sealed group vector when a credential reply exceeds the inline
 * array. The reply carries the exact count and one read-only shared-memory
 * descriptor in SCM_RIGHTS. Inline replies carry no descriptor. */
#define TU_USER_EXTENDED_GROUPS (UINT32_C(1) << 31)

enum tunix_user_operation {
    TU_USER_STATUS = 0, ///< Current revision and setup/degraded flags; no secret fields.
    TU_USER_AUTHENTICATE =
        1, ///< purpose/name/password; result is conversation-bound, not a credential grant.
    TU_USER_PASSWORD =
        2, ///< Existing password plus new_password; root administration is separately admitted.
    TU_USER_ADD =
        3, ///< Authorized account-administrator creation; gid=UINT32_MAX requests a private group.
    TU_USER_MODIFY = 4,
    TU_USER_DELETE = 5,
    TU_GROUP_ADD = 6,
    TU_GROUP_RENAME = 7,
    TU_GROUP_DELETE = 8,
    TU_GROUP_MEMBER = 9,
    TU_USER_SETUP = 10, ///< Fresh privileged login worker and explicit firstboot marker only.
    TU_USER_SESSION_OPEN = 11,  ///< Consume a verified login attempt at its exact account revision.
    TU_USER_SESSION_CLOSE = 12, ///< Attested init supervisor retires one exact login identity.
    TU_USER_SESSION_NEXT = 13,  ///< Ascending identity cursor; zero reply.session means end.
    TU_USER_LOOKUP = 14,
    TU_GROUP_LOOKUP = 15,
    TU_USER_SESSION_RESTORE =
        16, ///< Init reconciles a live kernel identity after provider replacement.
    TU_USER_STORAGE_AUTHORIZE = 17, ///< Attested storage peer + one kernel-made requester proof FD.
        // Reply.session identifies the checked requester process; uid is its
        // principal. This reply is bound to the conversation, never a bearer cap.
    TU_USER_REMOTE_SESSION = 18, ///< Verify a password and authorize one account-bound session fork.
    TU_USER_SSH_KEY_CHECK = 19, ///< Check the account and key policy. No credential decision.
    TU_USER_SSH_KEY_VERIFIED = 20, ///< Approved monitor verified the signature and connection binding.
    TU_USER_UNLOCK = 21 ///< Display policy only. Revision carries the physical seat lock serial.
};

enum tunix_user_status { TU_USER_DEGRADED = 1, TU_USER_NEEDS_SETUP = 2 };

enum tunix_user_purpose { TU_USER_LOGIN = 1, TU_USER_SU = 2, TU_USER_SUDO = 3, TU_USER_PASSWD = 4 };

enum tunix_user_edit {
    TU_USER_EDIT_NAME = 1,
    TU_USER_EDIT_HOME = 2,
    TU_USER_EDIT_SHELL = 4,
    TU_USER_EDIT_DESCRIPTION = 8,
    TU_USER_EDIT_GROUP = 16,
    TU_USER_EDIT_LOCK = 32,
    TU_USER_EDIT_UNLOCK = 64,
    TU_USER_EDIT_ADD_MEMBER = 128,
    TU_USER_CREATE_HOME = 256, ///< ADD only: prepare /home/NAME privately before canonical commit.
    /** TU_USER_ADD or TU_GROUP_ADD only. Allocate from 100–999, including
     * an automatically created private group. Exhaustion returns ENOSPC.
     * Omit for ordinary login IDs starting at 1000. No operation allocates
     * a core ID (0–99) or confers a service role. */
    TU_USER_CREATE_SYSTEM = 512
};

/** Public login roster record. started_ns is CLOCK_REALTIME, zero if unknown.
 * This is observation, never an authentication token or process-management cap. */
struct tunix_user_session {
    uint64_t identity, terminal, generation, started_ns;
    int32_t pid;
    uint32_t uid;
    char name[33], terminal_name[32];
    uint8_t reserved[7];
};

struct tunix_user_request {
    uint32_t version, size, operation, flags;
    uint64_t sequence,
        revision; ///< No sequence reuse; revision guards edits against stale observations.
    uint32_t purpose,
        gid; ///< Purpose is checked policy; gid selects a primary group for ADD/MODIFY.
    char name[33], replacement[33];
    union {
        char description[129];
        char ssh_key_digest[129]; ///< SSH operations: lowercase SHA-256 hex over "algorithm base64".
    };
    char home[257], shell[257];
    /** Current/verification phrase and proposed replacement. SETUP requires
     * matching nonempty fields. Canonical zero padding; wipe after every call. */
    char password[TUNIX_USER_PASSWORD], new_password[TUNIX_USER_PASSWORD];
    uint8_t reserved[3];
    struct tunix_user_session session_record;
};

struct tunix_user_reply {
    uint32_t version, size;
    uint64_t sequence, revision;
    int32_t error; ///< Positive errno; degraded flags can mean a canonical edit already committed.
    uint32_t password_change_required;
    uint32_t uid, gid, group_count,
        flags; ///< Descriptive result; only privileged login applies credentials.
    uint32_t groups
        [TUNIX_USER_GROUPS]; ///< Includes the primary GID exactly once; never silently truncated.
    uint64_t session, terminal,
        generation; ///< Exact login/TTY observations; no process-management authority.
    char name[33], home[257], shell[257];
    uint8_t reserved[5];
    struct tunix_user_session session_record;
};
#ifdef __cplusplus
static_assert(sizeof(tunix_user_session) == 112);
static_assert(sizeof(tunix_user_request) == 1888);
static_assert(sizeof(tunix_user_reply) == 800);
#endif
