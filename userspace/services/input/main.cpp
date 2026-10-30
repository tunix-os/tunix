#include <tunix/input_service.h>
#include <tunix/service.h>
#include <errno.h>
#include <stdio.h>
#include <time.h>

// This first transport consumer deliberately leaves report interpretation to
// the HID module. It never receives device registers or DMA buffer addresses.
extern "C" int main() {
    if (tunix_service_role() != TU_ROLE_INPUT || tunix_input_service(TU_INPUT_BIND, nullptr))
        return 1;
#if TUNIX_USB_RUNTIME_TEST
    if (tunix_input_service(TU_INPUT_BIND, nullptr) != -1 || errno != EBUSY)
        return 4;
    tunix_input_description rejected{};
    rejected.handle = {64, 0, 1};
    if (tunix_input_service(TU_INPUT_DESCRIBE, &rejected) != -1 || errno != ENOENT)
        return 5;
#endif
    setvbuf(stdout, nullptr, _IONBF, 0);
    puts("input: signed USB report consumer ready");
    tunix_input_description description{};
    while (!tunix_input_service(TU_INPUT_ENUMERATE, &description)) {
    }
    for (;;) {
        tunix_input_event event{};
        const auto result = tunix_input_service(TU_INPUT_NEXT, &event);
        if (result == -1 && errno == EAGAIN) {
            const timespec delay{0, 1000000};
            nanosleep(&delay, nullptr);
            continue;
        }
        if (result)
            return 2;
#if TUNIX_USB_RUNTIME_TEST
        if (event.kind == TU_INPUT_REPORT)
            printf("input-test: report generation=%llu bytes=%u\n",
                   (unsigned long long)event.handle.generation, event.bytes);
#endif
        if (event.kind == TU_INPUT_ATTACHED) {
            description = {};
            description.handle = event.handle;
            const auto found = tunix_input_service(TU_INPUT_DESCRIBE, &description);
            if (found && errno != ENOENT)
                return 3;
        }
#if TUNIX_USB_RUNTIME_TEST
        if (event.kind == TU_INPUT_DETACHED) {
            description = {};
            description.handle = event.handle;
            if (tunix_input_service(TU_INPUT_DESCRIBE, &description) != -1 || errno != ENOENT)
                return 6;
            printf("input-test: stale generation=%llu rejected\n",
                   (unsigned long long)event.handle.generation);
        }
#endif
        if (event.kind == TU_INPUT_LOST) {
            description = {};
            while (!tunix_input_service(TU_INPUT_ENUMERATE, &description)) {
            }
        }
    }
}
