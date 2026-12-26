// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

// Build both declared and unmarked variants. The Linux reference exercises
// unwinding through the latter. Tunix must refuse it and run the former.
static thread_local unsigned calls;
static bool ready;
static bool* retired;

__attribute__((constructor)) static void start() {
    ready = true;
}

__attribute__((destructor)) static void finish() {
    if (retired)
        *retired = true;
}

extern "C" bool track(bool* unloaded) {
    retired = unloaded;
    return ready;
}

extern "C" void invoke(void (*callback)()) {
    callback();
    throw ++calls;
}
