#pragma once
#include <stdint.h>

/** Private login-worker conversation on the physical boot VT. A prompt packet
 * is followed by one response packet including its terminating NUL. NOTICE
 * updates the status line without requesting a reply. FINISH is
 * acknowledged by display policy only after the greeter and its seat retire. */
enum { TU_GREETER_POLICY = 'G', TU_GREETER_DIALOG = 'D', TU_GREETER_PROMPT = 'P', TU_GREETER_SECRET = 'S',
       TU_GREETER_NOTICE = 'N', TU_GREETER_FINISH = 'F', TU_GREETER_RETIRED = 'R' };
struct tunix_greeter_prompt {
    uint32_t operation, capacity;
    char label[128];
};

/** Both connections must originate in PID 1. Serial distinguishes login
 * attempts while display policy pairs their immutable connection identities. */
struct tunix_greeter_endpoint {
    uint64_t serial, purpose;
};
