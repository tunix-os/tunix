// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

/** @file
 * Storage broker control plane. Data IO never passes through this RPC.
 * Bootstrap is init-attested; authorization binds a kernel-stamped requester
 * proof to a process-bound user-srv conversation. Replies are not bearer
 * credentials. Successful OPEN transfers one already attenuated kernel FD. */
#pragma once
#include <stdint.h>
#include <tunix/service.h>
#include <tunix/storage.h>
#define TUNIX_STORAGE_SERVICE_VERSION 1

enum {
    TU_STORAGE_BROKER_BOOTSTRAP = 0,
    TU_STORAGE_BROKER_FINISH = 1,
    TU_STORAGE_BROKER_OPEN = 2,
    TU_STORAGE_BROKER_STATUS = 3
};

enum {
    TU_STORAGE_BROKER_DATA = 1,
    TU_STORAGE_BROKER_EDIT = 2,
    TU_STORAGE_BROKER_PROBE = 3,
    TU_STORAGE_BROKER_LAYOUT_READ = 4,
    TU_STORAGE_BROKER_UUID_DATA = 5, ///< Full partition by TU_STORAGE_NARROW_UUID.
    TU_STORAGE_BROKER_LABEL_DATA = 6, ///< Full partition by TU_STORAGE_NARROW_LABEL.
    TU_STORAGE_BROKER_PARTUUID_DATA = 7, ///< Full partition by TU_STORAGE_NARROW_PARTUUID.
    /** One use by the authenticated foreground compositor. device is a
     * TU_DEV_PARTITION ID. access selects READ or READ|WRITE. Unmount uses
     * access=0 and the exact attachment ID in first. No password or raw IO. */
    TU_STORAGE_BROKER_MEDIA = 8
};

/** Init-only launch/restart. user_scope is the supervised account directory;
 * replacement_scope=-1 launches, otherwise it names this supervisor's retired
 * storage directory. Child FD6 is a connect-only account-provider snapshot that
 * cannot follow replacement, publish names, transfer or survive fork/exec. */
struct tunix_storage_launch {
    uint32_t version, size;
    int32_t user_scope, replacement_scope;
};

/** Copied v1 control request. OPEN selects a kind and boot-local device ID;
 * zero sectors requests the remaining admitted source extent. Partition numbers
 * are one-based, zero means whole disk. Only EDIT accepts editable-slot masks.
 * No caller-supplied field attests identity or an authorization decision. */
struct tunix_storage_service_request {
    uint32_t version, size, operation, kind;
    uint64_t sequence, device;
    uint32_t partition, access;
    uint64_t first, sectors, slots[2];
    char password[512]; ///< Wipe after the conversation; never store or log.
};

/** One reply at the request sequence. Positive error is a definitive broker
 * refusal. Successful OPEN transfers exactly one CLOEXEC descriptor; other
 * operations transfer none. Transport failure after submission never authorizes
 * automatic replay of a command with possibly unknown effects. */
struct tunix_storage_service_reply {
    uint32_t version, size;
    uint64_t sequence;
    int32_t error;
    uint32_t ready;
    uint64_t device;
};
#ifdef __cplusplus
static_assert(sizeof(tunix_storage_launch) == 16);
static_assert(sizeof(tunix_storage_service_request) == 584);
static_assert(sizeof(tunix_storage_service_reply) == 32);
extern "C" {
#endif
/** One fresh bounded control conversation; no replay after submission. A
 * definitive server errno is returned in reply.error, transport errors as -1.
 * result_fd receives ownership only on successful OPEN. bootstrap_descriptor
 * is -1 except init enrollment. All pointers are caller-owned userspace data. */
int tunix_storage_service_call(int scope, const struct tunix_storage_service_request*,
                               struct tunix_storage_service_reply*, int bootstrap_descriptor,
                               int* result_fd);
int tunix_service_start_storage(const struct tunix_storage_launch*, struct tunix_service_launch*);
#ifdef __cplusplus
}
#endif
