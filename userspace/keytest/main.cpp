#include <tunix.h>
#include <pthread.h>

namespace {
__thread int static_tls_probe = 73;
int static_value = 19;
__thread int* static_tls_pointer = &static_value;

void print(const char* text) {
    write(1, text, strlen(text));
}

bool equal(const char* a, const char* b) {
    while (*a && *a == *b) {
        ++a;
        ++b;
    }
    return *a == *b;
}

void check(bool condition, const char* reason) {
    if (condition)
        return;
    print("keytest: FAILED ");
    print(reason);
    print("\n");
    _exit(1);
}

volatile int signal_count = 0;

void signal_handler(int) {
    signal_count = signal_count + 1;
}

void pause_short() {
    const timespec time{0, 30000000};
    nanosleep(&time, nullptr);
}

void tests() {
    termios original;
    check(tcgetattr(0, &original) == 0 && isatty(0), "terminal attributes");
    check(lseek(0, 0, SEEK_SET) == -1 && errno == ESPIPE, "terminal cannot seek");
    check(tcflush(0, TCIFLUSH) == 0, "input flush");
    char buffer[256]{};
    print("keytest: canonical partial ready\n");
    check(read(0, buffer, 2) == 2 && buffer[0] == 'a' && buffer[1] == 'b', "partial line");
    check(read(0, reinterpret_cast<void*>(1), 1) == -1 && errno == EFAULT, "checked read buffer");
    check(read(0, buffer, sizeof(buffer)) == 2 && buffer[0] == 'c' && buffer[1] == '\n',
          "EFAULT retains input");
    print("keytest: empty EOF ready\n");
    check(read(0, buffer, sizeof(buffer)) == 0, "empty canonical EOF");
    print("keytest: data EOF ready\n");
    check(read(0, buffer, 2) == 2 && buffer[0] == 'x' && buffer[1] == 'y', "EOF prefix");
    check(read(0, buffer, sizeof(buffer)) == 1 && buffer[0] == 'z', "EOF suffix");
    check(fcntl(0, F_SETFL, O_NONBLOCK) == 0 && read(0, buffer, 1) == -1 && errno == EAGAIN,
          "EOF not permanent");
    check(fcntl(0, F_SETFL, 0) == 0, "restore blocking input");
    print("keytest: queued EOF ready\n");
    const timespec queued_time{0, 200000000};
    nanosleep(&queued_time, nullptr);
    check(read(0, buffer, 2) == 2 && buffer[0] == 'a' && buffer[1] == '\n', "queued line");
    check(read(0, buffer, sizeof(buffer)) == 0, "separate EOF survives exact-size line read");
    print("keytest: kill line ready\n");
    check(read(0, buffer, sizeof(buffer)) == 3 && buffer[0] == 'o' && buffer[1] == 'k' &&
              buffer[2] == '\n',
          "canonical kill editing");
    termios raw = original;
    raw.c_lflag &= ~(ICANON | ECHO);
    raw.c_cc[VMIN] = 1;
    check(tcsetattr(0, TCSAFLUSH, &raw) == 0, "noncanonical attributes");
    print("keytest: raw character ready\n");
    check(read(0, buffer, 1) == 1 && buffer[0] == 'R', "raw input without Enter");
    print("keytest: raw NUL ready\n");
    check(read(0, buffer, 1) == 1 && buffer[0] == 0, "raw control NUL");
    raw.c_cc[VMIN] = 0;
    check(tcsetattr(0, TCSANOW, &raw) == 0 && read(0, buffer, 1) == 0, "VMIN zero");
    raw.c_cc[VTIME] = 1;
    check(tcsetattr(0, TCSANOW, &raw) == -1 && errno == EINVAL, "unsupported timer rejected");
    raw.c_cc[VTIME] = 0;
    raw.c_cc[VMIN] = 1;
    check(tcsetattr(0, TCSAFLUSH, &raw) == 0, "restore blocking raw");

    struct sigaction action {};

    action.sa_handler = signal_handler;
    check(sigaction(SIGUSR1, &action, nullptr) == 0, "read signal handler");
    auto child = fork();
    check(child >= 0, "signal child");
    if (!child) {
        pause_short();
        kill(getppid(), SIGUSR1);
        _exit(0);
    }
    check(read(0, buffer, 1) == -1 && errno == EINTR, "signal interrupts terminal read");
    check(waitpid(child, nullptr, 0) == child, "reap signal child");
    action.sa_flags = SA_RESTART;
    check(sigaction(SIGUSR1, &action, nullptr) == 0, "restart read handler");
    child = fork();
    check(child >= 0, "restart child");
    if (!child) {
        pause_short();
        kill(getppid(), SIGUSR1);
        _exit(0);
    }
    print("keytest: restarted read ready\n");
    check(read(0, buffer, 1) == 1 && buffer[0] == 's' && signal_count == 2,
          "restarted terminal read");
    check(waitpid(child, nullptr, 0) == child, "reap restart child");
    // Killing a driver client while it is blocked must not leave terminal
    // locks/descriptor pins held or prevent process retirement.
    child = fork();
    check(child >= 0, "blocked reader child");
    if (!child) {
        read(0, buffer, 1);
        _exit(9);
    }
    pause_short();
    check(kill(child, SIGKILL) == 0, "kill blocked reader");
    int status;
    check(waitpid(child, &status, 0) == child && WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL,
          "blocked reader cleanup");
    check(tcsetattr(0, TCSAFLUSH, &original) == 0, "restore canonical terminal");
    print("tunix: VFS and PS/2 keyboard tests passed\n");
}
}

#if TUNIX_SELF_TESTS
static void* static_pie_thread(void*) {
    check(static_tls_probe == 73 && errno == 0, "static PIE fresh thread TLS");
    check(static_tls_pointer == &static_value && *static_tls_pointer == 19,
          "static PIE relocated TLS template");
    static_tls_probe = 91;
    return reinterpret_cast<void*>(uintptr_t(91));
}
#endif

extern "C" int main(int, char**, char**) {
    check(static_tls_probe++ == 73 && static_tls_probe == 74, "static PIE TLS");
    check(static_tls_pointer == &static_value && *static_tls_pointer == 19,
          "static PIE initial TLS relocation");
    static_tls_pointer = nullptr;
#if TUNIX_SELF_TESTS
    pthread_t thread;
    void* result;
    check(!pthread_create(&thread, nullptr, static_pie_thread, nullptr) &&
              !pthread_join(thread, &result) && uintptr_t(result) == 91 && static_tls_probe == 74,
          "static PIE pthread TLS isolation");
    print("userspace: static PIE pthread TLS passed\n");
#endif

    print("keytest: type a line; Backspace edits, Enter submits, Ctrl-D ends input.\n");
    for (;;) {
        print("keytest: ready> ");
        char buffer[257];
        const auto count = read(0, buffer, sizeof(buffer) - 1);
        if (count < 0) {
            if (errno == EINTR)
                continue;
            check(false, "read");
        }
        if (!count) {
            print("\nkeytest: EOF\n");
            return 0;
        }
        buffer[count] = 0;
        print("keytest: received: ");
        write(1, buffer, size_t(count));
        if (equal(buffer, "__test__\n"))
            tests();
    }
}
