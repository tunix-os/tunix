#pragma once
#include <fcntl.h>
#include <pty.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <sys/wait.h>

namespace {
bool console_cpu_ns(int pid, uint64_t& ns) {
    struct tunix_process_query_v2 query{};
    query.version = 2;
    query.bytes = sizeof(query);
    query.pid = pid;
    if (tunix_process_query_v2(&query) || query.count != 1 ||
        !(query.records[0].base.valid & TU_PROCESS_CPU_VALID)) return false;
    ns = query.records[0].user_ns + query.records[0].kernel_ns;
    return true;
}

bool paint_restart_signature() {
    const auto child = fork();
    if (!child) {
        const auto fd = open("/dev/tty0", O_WRONLY | O_NOCTTY);
        constexpr char text[] = "\033[2J\033[H\033[97mG3KEEP";
        winsize fence{};
        _exit(fd >= 0 && write(fd, text, sizeof(text) - 1) == sizeof(text) - 1 &&
              !ioctl(fd, TIOCGWINSZ, &fence) ? 0 : 1);
    }
    int status;
    return child > 0 && waitpid(child, &status, 0) == child && !status;
}

// Vary the visible text on every line so scrolling cannot produce a clean frame.
bool scroll_as_client(int terminal_pid) {
    const int output = open("/dev/tty0", O_WRONLY | O_NOCTTY);
    if (output < 0) return false;
    uint64_t before, after;
    winsize observed{};
    if (ioctl(output, TIOCGWINSZ, &observed) || !console_cpu_ns(terminal_pid, before)) return false;
    timespec start{}, end{};
    if (clock_gettime(CLOCK_MONOTONIC, &start)) return false;
    char lines[2048];
    size_t size = 0;
    for (unsigned batch = 0; batch < 8; ++batch) {
        size = 0;
        for (unsigned i = 0; i < 16; ++i)
            size += snprintf(lines + size, sizeof(lines) - size,
                             "G3 scroll row %03u ABCDEFGHIJKLMNOPQRSTUVWXYZ\n", batch * 16 + i);
        if (write(output, lines, size) != ssize_t(size)) return false;
    }
    // An ordered terminal ioctl waits for the service to process prior output.
    if (ioctl(output, TIOCGWINSZ, &observed) || !console_cpu_ns(terminal_pid, after) || after < before)
        return false;
    if (clock_gettime(CLOCK_MONOTONIC, &end)) return false;
    const auto elapsed = uint64_t(end.tv_sec - start.tv_sec) * 1000000000 + end.tv_nsec - start.tv_nsec;
    close(output);
    dprintf(1, "console-test: 128 scroll lines, terminal CPU %llu ns, elapsed %llu ns\n",
            static_cast<unsigned long long>(after - before), static_cast<unsigned long long>(elapsed));
    return true;
}

bool qualify_console_scroll(int terminal_pid) {
    // Signed init has a bootstrap diagnostic output bypass. Exercise the
    // ordinary client path with a child that does not inherit its role.
    const auto child = fork();
    if (!child) _exit(scroll_as_client(terminal_pid) ? 0 : 1);
    int status = -1;
    return child > 0 && waitpid(child, &status, 0) == child && !status;
}

volatile sig_atomic_t window_changes;
void window_changed(int) { window_changes = window_changes + 1; }

// Use a separate session and VT so the interactive shell can still acquire
// its own controlling terminal. PTY geometry is independent of scanout.
bool qualify_console_resize() {
    const auto child = fork();
    if (child < 0) return false;
    if (!child) {
        if (tunix_rebind_display_terminal(0) != -1 || errno != EPERM ||
            tunix_start_display_terminal(0) != -1 || errno != EPERM || setsid() < 0) _exit(1);
        const int vt = open("/dev/tty1", O_RDWR | O_NOCTTY);
        if (vt < 0 || ioctl(vt, TIOCSCTTY, 0)) _exit(2);
        struct sigaction action{};
        action.sa_handler = window_changed;
        sigemptyset(&action.sa_mask);
        if (sigaction(SIGWINCH, &action, nullptr)) _exit(3);
        winsize original{}, other{7, 13, 0, 0}, got{};
        int master, slave;
        if (ioctl(vt, TIOCGWINSZ, &original) || original.ws_row < 2 || original.ws_col < 2 ||
            openpty(&master, &slave, nullptr, nullptr, &other)) _exit(4);
        dprintf(1, "console-test: viewport %u columns %u rows\n",
                unsigned(original.ws_col), unsigned(original.ws_row));
        auto smaller = original;
        --smaller.ws_row;
        --smaller.ws_col;
        if (ioctl(vt, TIOCSWINSZ, &smaller) || !window_changes ||
            ioctl(vt, TIOCGWINSZ, &got) || got.ws_row != smaller.ws_row || got.ws_col != smaller.ws_col)
            _exit(5);
        const auto signals = window_changes;
        if (ioctl(vt, TIOCSWINSZ, &smaller) || window_changes != signals ||
            ioctl(slave, TIOCGWINSZ, &got) || got.ws_row != other.ws_row || got.ws_col != other.ws_col ||
            ioctl(vt, TIOCSWINSZ, &original) || window_changes != signals + 1) _exit(6);
        _exit(0);
    }
    int status = -1;
    if (waitpid(child, &status, 0) != child || status) {
        dprintf(2, "console-test: resize child status=%d\n", status);
        return false;
    }
    return true;
}
}
