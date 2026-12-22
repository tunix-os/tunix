// Copyright (c) 2026 Tunix contributors
// SPDX-License-Identifier: GPL-2.0-or-later
/** @file
 * Administrative settings on a private user-srv connection. Only the active
 * desktop login can enroll. Opening the directory does not confer authority.
 * Use one scope per conversation. Never replay an apply after a lost reply.
 */
#pragma once
#include <stdint.h>
#include <tunix/abi.h>
#include <tunix/user_service.h>

enum tunix_settings_login_operation {
    TU_LOGIN_DESKTOP_USERS = 10, ///< TU_LOGIN_CONTROL, no pointer. Returns a CLOEXEC directory.
    TU_LOGIN_DESKTOP_REVIEW = 11 ///< user-srv only. Check the connected process and active login.
};

/** The account service copies the peer stamps from the accepted endpoint.
 * A nonzero seat must still match the current unlocked activation. */
struct tunix_desktop_review {
    uint64_t process, image, login, seat;
    int32_t pid;
    uint32_t uid;
};

/** Distinct from account packets on the same SOCK_SEQPACKET listener. */
#define TUNIX_SETTINGS_V1 UINT32_C(0x54530101)

enum tunix_settings_scope { TU_SETTINGS_TIME = 1, TU_SETTINGS_USERS = 2 };

enum tunix_settings_operation {
    TU_SETTINGS_READ = 1, ///< Read effective settings without unlocking.
    TU_SETTINGS_UNLOCK,   ///< Verify the invoking admin. UID zero supplies no password.
    TU_SETTINGS_APPLY     ///< Consume one unlock against its original configuration.
};

enum tunix_settings_status {
    TU_SETTINGS_ADMIN = 1,      ///< The login may request an unlock.
    TU_SETTINGS_SUPERVISED = 2, ///< The SNTP supervisor is available.
    TU_SETTINGS_RUNNING = 4,    ///< The supervisor reports a running client.
    TU_SETTINGS_RELOAD = 8,     ///< State may have changed. Read it before making another edit.
    TU_SETTINGS_MANAGED = 16    ///< A configured runit job owns automatic clock adjustments.
};

#define TUNIX_TIME_CONFIG "/etc/time.conf"
#define TUNIX_DEFAULT_NTP "pool.ntp.org"
// Same input budget as the libc timezone selector. The DNS buffer includes
// room for an absolute hostname's trailing dot and terminating NUL.
#define TUNIX_ZONE_BYTES (2 * (TU_NAME_MAX + 1) + 96)
#define TUNIX_NTP_BYTES 256

/** Stored preferences. The manual UTC instant is deliberately never persisted. */
struct tunix_time_settings {
    char zone[TUNIX_ZONE_BYTES];  ///< Name relative to /usr/share/zoneinfo.
    char server[TUNIX_NTP_BYTES]; ///< DNS hostname, IPv4 or IPv6 literal, without port.
    uint32_t hours;               ///< 12 or 24.
    uint32_t automatic;           ///< 1 enables the runit SNTP job, 0 stops it.
};

/** Local login administration. Existing targets must match both name and UID.
 * Passwords are mandatory at creation and optional when updating. */
enum tunix_user_action { TU_ACCOUNT_CREATE = 1, TU_ACCOUNT_UPDATE, TU_ACCOUNT_REMOVE };
struct tunix_settings_user {
    uint32_t action, uid, administrator;
    char name[33], description[129], secret[TUNIX_USER_PASSWORD];
};

/** Zero unused fields and string padding. Sequence starts at one. A manual
 * step is allowed only with automatic time disabled. */
struct tunix_settings_request {
    uint32_t version, size, operation, scope;
    uint64_t sequence;
    union {
        struct tunix_time_settings time;
        struct tunix_settings_user user;
    };
    int64_t utc_seconds; ///< Seconds since 1970-01-01 UTC, valid when set_clock is one.
    uint32_t set_clock, reserved;
    char password[TUNIX_USER_PASSWORD]; ///< Unlock only. Wipe after sending.
};

/** A successful unlock returns a deadline in CLOCK_MONOTONIC nanoseconds.
 * It conveys no transferable token. Other replies leave the deadline zero. */
struct tunix_settings_reply {
    uint32_t version, size;
    uint64_t sequence;
    int32_t error; ///< Positive errno or zero.
    uint32_t status;
    uint64_t until;
    struct tunix_time_settings time;
};

#ifdef __cplusplus
static_assert(sizeof(tunix_desktop_review) == 40);
static_assert(sizeof(tunix_settings_request) == 1424);
static_assert(sizeof(tunix_settings_reply) == 904);
#endif
