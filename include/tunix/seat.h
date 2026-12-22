// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once

#include <stdint.h>
#include <tunix/login.h>

/** Private input-srv to compositor event record. Codes use the Wayland evdev
 * numbering. Motion and scroll are signed, with positive y pointing down. */
struct tunix_seat_event {
    uint32_t kind, time;
    int32_t a, b;
};

#define TU_SERVICE_SEAT_CONTROL 21u
#define TUNIX_DISPLAY_CONTROL_PATH "/run/display-srv.sock"
#define TU_SERVICE_SEAT_OFFER 24u
#define TU_SERVICE_SEAT_REDEEM 25u
#define TU_SERVICE_SEAT_RELEASE 26u
#define TU_SERVICE_SEAT_GUARD 29u
#define TU_INPUT_GRAPHICAL_SEAT 16u
#define TU_INPUT_SWITCH_GRAPHICAL 17u
#define TU_SEAT_PACKET_EVENTS 32u ///< Dispatch quantum. Socket buffers have separate accounting.

enum {
    TU_SEAT_PREPARE = 1, ///< Arm a fresh receive-only endpoint for one post-exec child.
    TU_SEAT_ACTIVATE,    ///< Deliver events only after the child's output is visible.
    TU_SEAT_PAUSE,       ///< End delivery and keep input suppressed during handoff.
    TU_SEAT_TEXT,       ///< Resume delivery to terminal-srv after restoring its output.
    TU_SEAT_PREPARE_BOOT_VT, ///< Signed policy child, bound to the boot VT selection.
    TU_SEAT_PREPARE_UNLOCK ///< Private child of the supervisor recovering a locked login.
};

/** The input service supplies its last observation. A changed generation
 * returns the new transmit-only descriptor, or a negative delivery state.
 * Existing descriptors remain valid only while that enrollment is active. */
struct tunix_graphical_seat {
    uint64_t generation;
    uint64_t input_sequence;
    uint64_t discard_through; ///< Account for these reports without delivering input.
    int32_t fd;
    uint32_t reserved;
};

enum { TU_SEAT_BLOCKED = -1, TU_SEAT_TERMINAL = -2, TU_SEAT_RETAIN = -3 };

/** Display policy to its compositor after the initial descriptor exchange.
 * A resume carries two fresh descriptors installed in that process. */
struct tunix_seat_transition {
    uint32_t operation, reserved;
    int32_t display_fd, seat_fd;
};
enum { TU_SEAT_SUSPEND_OUTPUT = 1, TU_SEAT_RESUME_OUTPUT, TU_SEAT_END_SESSION, TU_SEAT_LOCKED };

/** Guarded physical login. The kernel retains the immutable identity separately
 * from the current presentation and input leases. A replacement supervisor
 * rotates the serial and must authenticate again. No field is a bearer token. */
struct tunix_seat_guard {
    uint64_t serial;                   ///< Nonzero attempt ID. Changes on recovery.
    uint64_t supervisor;               ///< Incarnation of the current display-srv.
    struct tunix_login_identity login; ///< Login being unlocked, retained across VT changes.
};

enum tunix_seat_guard_operation {
    TU_GUARD_INSPECT, ///< init, display-srv or user-srv. ENOENT if unlocked.
    TU_GUARD_BEGIN,   ///< display-srv freezes an active redeemed login.
    TU_GUARD_RECOVER, ///< Replacement display-srv adopts a protected login.
    TU_GUARD_AUTH,    ///< Returns a CLOEXEC user-srv discovery descriptor.
    TU_GUARD_APPROVE, ///< user-srv records one checked password decision.
    TU_GUARD_RELEASE  ///< Supervisor consumes it after retiring the greeter.
};

enum {
    TU_SEAT_RESET,
    TU_SEAT_KEY,      /**< a is the key code. b is 1 for down or 0 for up. */
    TU_SEAT_MOTION,   /**< a and b are relative horizontal and vertical pixels. */
    TU_SEAT_BUTTON,   /**< a is the button code. b is 1 for down or 0 for up. */
    TU_SEAT_SCROLL,   /**< a and b are horizontal and vertical wheel steps. */
    TU_SEAT_MOTION_ABSOLUTE /**< Axes range from zero to INT32_MAX. -1 keeps the current axis. */
};

#ifdef __cplusplus
extern "C" {
#endif
/** An invitation from the foreground compositor. Only signed display-srv may
 * redeem it, after matching the connection peer to the exact process. */
struct tunix_seat_offer {
    uint64_t process, serial;
    int32_t pid;
    uint32_t reserved;
};
#ifdef __cplusplus
static_assert(sizeof(tunix_seat_offer) == 24);
#endif
/** Signed services only. INSPECT writes a snapshot. BEGIN and RECOVER take
 * NULL. Other operations check a prior snapshot and fail ESTALE on turnover.
 * AUTH returns a private descriptor. All other operations return 0 on success.
 * Failures return -1 with errno set. A failed RELEASE leaves the guard active. */
int tunix_seat_guard_control(unsigned operation, struct tunix_seat_guard*);
int tunix_offer_seat(struct tunix_seat_offer*);
int tunix_redeem_seat(int accepted_socket, const struct tunix_seat_offer*);
int tunix_release_seat(int accepted_socket, const struct tunix_seat_offer*);
/** The trusted display supervisor prepares a session in its live child.
 * PREPARE returns the child descriptor. ACTIVATE confirms that same child.
 * PAUSE and TEXT take a zero child PID. */
int tunix_seat_control(unsigned operation, int32_t child);
#ifdef __cplusplus
}
#endif
