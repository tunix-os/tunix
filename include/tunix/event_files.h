// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

/** @file
 * File descriptors for kernel signal and timer events.
 * Native and Linux callers share record layouts on x86-64.
 */
#pragma once

enum {
    TU_SIGNALFD = 282,
    TU_TIMERFD_CREATE = 283,
    TU_TIMERFD_SETTIME = 286,
    TU_TIMERFD_GETTIME = 287,
    TU_SIGNALFD4 = 289,
    TU_TFD_ABSTIME = 1,
    TU_TFD_CANCEL_ON_SET = 2,
};
