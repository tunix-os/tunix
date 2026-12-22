// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <sys/types.h>
#include <termios.h>
#include <sys/ioctl.h>
#ifdef __cplusplus
extern "C" {
#endif
/** Allocate both ends without acquiring a controlling terminal. Optional name
 * storage must fit the whole ptsname; prefer ptsname_r for a bounded copy.
 * On failure no descriptors are returned. Output FDs are not CLOEXEC. */
int openpty(int*, int*, char*, const struct termios*, const struct winsize*);
/** openpty + fork + login_tty. Parent receives the master and child PID;
 * the child owns the slave on descriptors 0/1/2 in a new session. */
pid_t forkpty(int*, char*, const struct termios*, const struct winsize*);
/** Create a session/controlling terminal, replace 0/1/2, then close fd if >2.
 * Descriptor/session changes preceding a later failure are not rolled back. */
int login_tty(int);
#ifdef __cplusplus
}
#endif
