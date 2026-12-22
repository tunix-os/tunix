// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <tunix/abi.h>
#include <tunix/terminal_cell.h>

/* Private signed-service transport. A request identity correlates one kernel
 * slot; it grants no authority outside the registered service incarnation. */
enum {
    TU_TERMINAL_BIND = 0,
    TU_TERMINAL_NEXT = 1,
    TU_TERMINAL_REPLY = 2,
    TU_TERMINAL_EMIT = 3,
    TU_TERMINAL_STATUS = 4,
    TU_TERMINAL_SIGNAL = 5,
    TU_TERMINAL_ENROLL = 6, // Client: argument=fd; returns id and control VA in token.
    TU_TERMINAL_KICK = 7,
    TU_TERMINAL_WAIT = 8, // Client: token=own identity, argument=request sequence.
    TU_TERMINAL_WAKE = 9, // Signed service only; notification conveys no data authority.
    TU_TERMINAL_NEXT_NOWAIT = 10,
    TU_TERMINAL_NEXT_TIMED = 11,
    // Signed terminal owner only: argument=first cell, size=cell byte count,
    // data=tunix_terminal_cell array; token=cursor cell or viewport cell count (hidden).
    // readable=TU_CURSOR_* shape from terminal_cursor.h; timing stays in the service.
    TU_TERMINAL_CELLS = 12,
    TU_TERMINAL_PTY_NEXT = 13, // argument selects a logical owner lane (1..2).
    TU_TERMINAL_PTY_NOWAIT = 14,
    TU_TERMINAL_PTY_REGISTER = 15, // Signed owner: register PTY workers for pair creation.
    TU_TERMINAL_PTY_BLOCK = 16, // token is an absolute monotonic deadline in ns, or zero to park indefinitely.
    TU_TERMINAL_VT_SELECT = 18, // Signed terminal owner: argument=physical VT index.
    TU_TERMINAL_VT_VISITED = 19, // Signed init only: latched demand-start mask.
    TU_TERMINAL_VT_BLOCK = 20, // Physical owner: same deadline convention as PTY_BLOCK.
    TU_TERMINAL_GEOMETRY = 21, // Signed owner: returns columns in argument and rows in size.
    TU_TERMINAL_VT_COUNT = 63, // Linux virtual-console capacity, with Tunix numbering from zero.
    TU_TERMINAL_PTY_LANES = 2,
    // Worker message operations occupy a separate namespace from syscall commands.
    TU_TERMINAL_INPUT = 1, /* Reserved legacy copied keyboard input. */
    TU_TERMINAL_READ = 2,
    TU_TERMINAL_ACK = 3,
    TU_TERMINAL_WRITE = 4,
    TU_TERMINAL_GET = 5,
    TU_TERMINAL_SET = 6,
    TU_TERMINAL_FLUSH = 7,
    TU_TERMINAL_LOST = 8,
    TU_TERMINAL_RESET = 9,
    TU_TERMINAL_ATTACH = 10,
    TU_TERMINAL_DETACH = 11,
    TU_TERMINAL_DIRECT_POLL = 12,
    TU_TERMINAL_SIZE = 13,  // Reply data is a tunix_winsize; no pixel-size claim.
    TU_TERMINAL_DRAIN = 14, // Owner drains accepted output before replying.
    TU_TERMINAL_CREATE = 15, // data contains tunix_pty_records.
    TU_TERMINAL_DESTROY = 16,
    TU_TERMINAL_RESIZE = 17,
    TU_TERMINAL_NEW_DISPLAY = 18, // argument is a fresh process-bound GPU lookup FD.
    TU_TERMINAL_MODE = 19, // Physical output control via TU_DISPLAY_CONSOLE_IOCTL.
    TU_TERMINAL_PARK_DISPLAY = 20, // Retire the scanout at a trusted policy handoff.
    TU_TERMINAL_TRANSFER = 256
};

struct tunix_terminal_message {
    uint64_t id, token;
    uint64_t terminal;   // Kernel-derived endpoint identity; zero is tty0; high-bit IDs select other physical VTs.
    uint32_t peer, lane; // 0 slave, 1 master; logical worker, never a CPU number.
    int64_t result;
    uint32_t operation, size, argument, readable;
    struct tunix_termios settings;
    uint8_t data[TU_TERMINAL_TRANSFER];
};

#ifdef __cplusplus
static_assert(sizeof(tunix_terminal_message) == 352);
extern "C" {
#endif
long tunix_terminal_service(unsigned operation, struct tunix_terminal_message* message);
#ifdef __cplusplus
}
#endif

/* Physical VTs have boot-lifetime identities disjoint from allocated PTYs.
 * tty0 preserves its original wire identity for existing service clients. */
/* Caller provides room for "tty62" and its terminator. */
static inline void tunix_terminal_vt_name(unsigned index, char name[6]) {
    name[0] = 't';
    name[1] = 't';
    name[2] = 'y';
    unsigned at = 3;
    if (index >= 10)
        name[at++] = (char)('0' + index / 10);
    name[at++] = (char)('0' + index % 10);
    name[at] = 0;
}

#define TU_TERMINAL_VT_BASE UINT64_C(0x8000000000000000)
static inline uint64_t tunix_terminal_vt_wire(unsigned index) {
    return index ? TU_TERMINAL_VT_BASE | index : 0;
}
static inline int tunix_terminal_is_vt(uint64_t terminal) {
    return !terminal || (terminal > TU_TERMINAL_VT_BASE &&
                        terminal < TU_TERMINAL_VT_BASE + TU_TERMINAL_VT_COUNT);
}
static inline unsigned tunix_terminal_vt_index(uint64_t terminal) {
    return (unsigned)(terminal & ~TU_TERMINAL_VT_BASE);
}
