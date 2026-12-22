// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

/** @file
 * Stable process login identity, independent of effective UID and POSIX SID.
 * Fork/exec retain it. Only a privileged, single-threaded login worker may set
 * its own identity once while leading a controlling-terminal session.
 * Names are descriptive; numeric credentials are changed through credential APIs.
 */
#pragma once
#include <stdint.h>
#define TUNIX_LOGIN_VERSION 1
#define TUNIX_LOGIN_NAME_MAX 32

enum tunix_login_operation { TU_LOGIN_GET = 0, TU_LOGIN_SET = 1, TU_LOGIN_INSPECT = 2 };

struct tunix_login_identity {
    uint32_t version, size;
    uint64_t identity; ///< Nonrecycled creator incarnation, not a process handle.
    uint32_t uid, reserved;
    uint64_t terminal, generation; ///< Original terminal identity and login generation.
    char name[33];
    uint8_t padding[7];
};

/** Root-only exact-process observation for supervisor reconciliation. A PID
 * alone is insufficient; process must match the nonrecycled incarnation. */
struct tunix_login_query {
    uint32_t version, size;
    int32_t pid;
    uint32_t reserved;
    uint64_t process;
    struct tunix_login_identity login;
};

/** Privileged login handoff on the worker's controlling physical terminal.
 * Stale endpoint/generation requests have no effect. PTYs use fchown/fchmod on
 * their already-retained slave descriptor instead of this physical-node hook. */
#define TUNIX_TTY_SET_OWNER 0x5484

struct tunix_login_terminal {
    uint32_t version, size, uid, gid, mode, reserved;
    uint64_t terminal, generation;
};

/** Immutable local-IPC connection snapshot, stamped by the kernel. These
 * values identify the connecting principal; they are not continuous credential
 * checks or proof of which process later uses a deliberately transferred FD.
 * Privileged login workers must close their control connection before exec. */
#define TUNIX_SO_LOGIN_PEER 0x54550002

struct tunix_login_peer {
    uint32_t version, size;
    uint64_t process; ///< Exact nonrecycled process incarnation.
    int32_t pid;
    uint32_t uid, gid, real_uid;
    struct tunix_login_identity login;
    uint64_t terminal, generation; ///< Controlling endpoint at connection setup.
};
#ifdef __cplusplus
static_assert(sizeof(tunix_login_identity) == 80);
static_assert(sizeof(tunix_login_peer) == 128);
static_assert(sizeof(tunix_login_terminal) == 40);
static_assert(sizeof(tunix_login_query) == 104);
extern "C" {
#endif
/** SET accepts uid/name only and has no copyout after mutation. GET returns
 * ENXIO before a login is established. Other failures return -1/errno. */
int tunix_login_control(unsigned operation, struct tunix_login_identity*);
int tunix_login_inspect(struct tunix_login_query*);
#ifdef __cplusplus
}
#endif
