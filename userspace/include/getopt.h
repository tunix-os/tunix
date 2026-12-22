// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <unistd.h>
#ifdef __cplusplus
extern "C" {
#endif
/** GNU-style long-option description. Parsing retains POSIX operand order. */
struct option {
    const char* name;
    int has_arg;
    int* flag;
    int val;
};

#define no_argument 0
#define required_argument 1
#define optional_argument 2
/** Accept unique long-option prefixes; optional arguments require '='.
 * optind=0 resets parsing. No argv permutation or single-dash long options. */
int getopt_long(int, char* const[], const char*, const struct option*, int*);
#ifdef __cplusplus
}
#endif
