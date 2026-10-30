#include <tunix.h>
#include <tunix/service.h>
#include <string.h>

namespace {

// Controlled init already owns fixed console descriptors. Direct writes work
// before a terminal service exists and reach both the framebuffer and COM1.
// Messages use explicit CRLF because no line discipline translates LF here.
void print(const char* text) {
    size_t remaining = strlen(text);
    while (remaining) {
        const auto count = write(1, text, remaining);
        if (count < 0 && errno == EINTR)
            continue;
        if (count <= 0)
            return;
        text += count;
        remaining -= size_t(count);
    }
}

bool sleep_once() {
    timespec remaining{1, 0};
    while (nanosleep(&remaining, &remaining) < 0) {
        if (errno != EINTR)
            return false;
    }
    return true;
}

[[noreturn]] void fail(const char* reason) {
    print("diagnostic: FAILED ");
    print(reason);
    print("\r\n");
    // A broken timer must not turn a failed diagnostic into a tight print loop.
    // PID 1 exit is fatal and leaves the kernel's panic screen for capture.
    _exit(1);
}

} // namespace

extern "C" int main(int argc, char** argv, char**) {
    print("diagnostic: embedded preflight init starting\r\n");
    if (argc != 1 || !argv || getpid() != 1 || getppid() != 0 || gettid() != 1 ||
        tunix_service_role() != TU_ROLE_INIT)
        fail("init identity or authenticated role");

    struct stat root{}, console{};
    if (stat("/", &root) || !S_ISDIR(root.st_mode) ||
        fstat(1, &console) || !S_ISCHR(console.st_mode))
        fail("embedded root or console descriptor");
    print("diagnostic: embedded root and console ready\r\n");

    timespec before{}, after{};
    if (clock_gettime(CLOCK_MONOTONIC, &before) || !sleep_once() ||
        clock_gettime(CLOCK_MONOTONIC, &after) ||
        after.tv_sec < before.tv_sec ||
        (after.tv_sec == before.tv_sec && after.tv_nsec <= before.tv_nsec))
        fail("monotonic clock or timer sleep");
    print("diagnostic: monotonic clock and timer sleep ready\r\n");

    // Do not start services, a shell, or an input loop. Physical USB input and
    // storage are not prerequisites for observing this first bring-up stage.
    // Hardware reports and automatic page replay are separate follow-up stages.
    print("diagnostic: hardware discovery results are in the boot output above\r\n");
    print("diagnostic: no disk logging; physical DMA protection is not qualified\r\n");
    print("diagnostic: preflight workload complete; remaining online\r\n");

    // PID 1 remains alive and sleeps without scrolling the completion screen.
    // Interrupt/firmware workers continue running; this is not a machine halt.
    for (;;) {
        if (!sleep_once())
            fail("idle timer sleep");
    }
}
