#pragma once
#include <stddef.h>
#include <signal.h>

namespace service::users {
/** Single-threaded interactive frontend state. Secrets use ordinary terminal
 * descriptors, including direct libc dispatch, and restore echo on every exit. */
extern volatile sig_atomic_t interrupted;
bool signals();
bool response(const char* prompt, char* output, size_t capacity, bool secret);
}
