// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include "../services/control_packet.hpp"
#include <fcntl.h>
#include <pty.h>
#include <tunix/render.h>
#include <tunix/display_metadata.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <sys/wait.h>

namespace {
// Open through the same exact-incarnation lookup as an unprivileged renderer.
int open_render_peer(uint64_t target) {
    char name[48];
    snprintf(name, sizeof(name), "render.%llu", (unsigned long long)target);
    return tunix_service_connect(TU_RENDER_SCOPE, name, SOCK_NONBLOCK);
}

bool await_render_context(int fd, uint64_t target) {
    tunix_render_opened opened{};
    pollfd ready{fd, POLLIN, 0};
    return fd >= 0 && poll(&ready, 1, 3000) == 1 &&
           recv(fd, &opened, sizeof(opened), MSG_TRUNC) == sizeof(opened) &&
           opened.provider == target && opened.context;
}

// Both endpoints and the allocation remain live throughout the negative import.
bool rejects_foreign_texture(int owner, int other) {
    tunix_render_request request{1, TU_RENDER_NEW_TEXTURE, 0, {}};
    request.arguments.layout = {8, 8, TU_RENDER_SAMPLE | TU_RENDER_TARGET, 0};
    tunix_render_completion done{};
    service::control::Received texture;
    pollfd ready{owner, POLLIN, 0};
    if (service::control::send(owner, &request, sizeof(request)) != sizeof(request) ||
        poll(&ready, 1, 3000) != 1 ||
        service::control::receive(owner, &done, sizeof(done), texture) != sizeof(done) ||
        done.sequence != 1 || done.error || texture.count != 1)
        return false;

    request = {1, TU_RENDER_BIND_TEXTURE, 0, {}};
    ready = {other, POLLIN, 0};
    service::control::Received reply;
    return service::control::send(other, &request, sizeof(request), texture.descriptors[0]) ==
               sizeof(request) &&
           poll(&ready, 1, 3000) == 1 &&
           service::control::receive(other, &done, sizeof(done), reply) == sizeof(done) &&
           done.sequence == 1 && done.error == ESTALE && !reply.count;
}

bool verify_gpu_peer(int scope, uint64_t previous, uint64_t& renderer) {
    tunix_service_endpoint peer{};
    if (tunix_service_query(scope, &peer))
        return false;
    tunix_display_query query{TU_DISPLAY_QUERY_METADATA, 0, 0, 0, peer.instance, 0};
    tunix_display_metadata output{};
    do {
        if (tunix_display_query_output(scope, &query, &output))
            return false;
        if (output.flags & TU_DISPLAY_CONNECTED)
            break;
        query.revision = output.revision;
        ++query.connector;
    } while (query.connector);
    renderer = output.flags & TU_DISPLAY_RENDER_IMPORT ? output.render_provider : 0;
    const auto target = renderer ? renderer : peer.instance;
    const auto pid = fork();
    if (!pid) {
        if (setgid(65534) || setuid(65534))
            _exit(1);
        const int fd = open_render_peer(target);
        if (fd < 0)
            _exit(!renderer && errno == ENODEV ? 0 : 2);
        if (!renderer || !await_render_context(fd, target))
            _exit(3);
        if (previous && previous != target) {
            const int other = open_render_peer(previous);
            if (!await_render_context(other, previous) || !rejects_foreign_texture(fd, other))
                _exit(4);
        }
        _exit(0);
    }
    int status;
    return pid > 0 && waitpid(pid, &status, 0) == pid && !status;
}

bool console_cpu_ns(int pid, uint64_t& ns) {
    struct tunix_process_query_v2 query{};
    query.version = 2;
    query.bytes = sizeof(query);
    query.pid = pid;
    if (tunix_process_query_v2(&query) || query.count != 1 ||
        !(query.records[0].base.valid & TU_PROCESS_CPU_VALID))
        return false;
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
                      !ioctl(fd, TIOCGWINSZ, &fence)
                  ? 0
                  : 1);
    }
    int status;
    return child > 0 && waitpid(child, &status, 0) == child && !status;
}

// Vary the visible text on every line so scrolling cannot produce a clean frame.
bool scroll_as_client(int terminal_pid) {
    const int output = open("/dev/tty0", O_WRONLY | O_NOCTTY);
    if (output < 0)
        return false;
    uint64_t before, after;
    winsize observed{};
    if (ioctl(output, TIOCGWINSZ, &observed) || !console_cpu_ns(terminal_pid, before))
        return false;
    timespec start{}, end{};
    if (clock_gettime(CLOCK_MONOTONIC, &start))
        return false;
    char lines[2048];
    size_t size = 0;
    for (unsigned batch = 0; batch < 8; ++batch) {
        size = 0;
        for (unsigned i = 0; i < 16; ++i)
            size += snprintf(lines + size, sizeof(lines) - size,
                             "G3 scroll row %03u ABCDEFGHIJKLMNOPQRSTUVWXYZ\n", batch * 16 + i);
        if (write(output, lines, size) != ssize_t(size))
            return false;
    }
    // An ordered terminal ioctl waits for the service to process prior output.
    if (ioctl(output, TIOCGWINSZ, &observed) || !console_cpu_ns(terminal_pid, after) ||
        after < before)
        return false;
    if (clock_gettime(CLOCK_MONOTONIC, &end))
        return false;
    const auto elapsed =
        uint64_t(end.tv_sec - start.tv_sec) * 1000000000 + end.tv_nsec - start.tv_nsec;
    close(output);
    dprintf(1, "console-test: 128 scroll lines, terminal CPU %llu ns, elapsed %llu ns\n",
            static_cast<unsigned long long>(after - before),
            static_cast<unsigned long long>(elapsed));
    return true;
}

bool qualify_console_scroll(int terminal_pid) {
    // Signed init has a bootstrap diagnostic output bypass. Exercise the
    // ordinary client path with a child that does not inherit its role.
    const auto child = fork();
    if (!child)
        _exit(scroll_as_client(terminal_pid) ? 0 : 1);
    int status = -1;
    return child > 0 && waitpid(child, &status, 0) == child && !status;
}

bool qualify_console_timings() {
    const int fd = open("/dev/tty0", O_RDONLY | O_NOCTTY);
    if (fd < 0)
        return false;
    auto exercise = [&] {
        tunix_display_timing_control first{TU_DISPLAY_TIMING_QUERY, 0, {}};
        tunix_display_timing_control second{TU_DISPLAY_TIMING_QUERY, 1, {}};
        if (ioctl(fd, TU_DISPLAY_TIMING_IOCTL, &first) ||
            ioctl(fd, TU_DISPLAY_TIMING_IOCTL, &second))
            return false;
        if (first.record.width != second.record.width ||
            first.record.height != second.record.height ||
            first.record.timing == second.record.timing ||
            first.record.refresh_mhz == second.record.refresh_mhz ||
            !(first.record.flags & TU_DISPLAY_CURRENT_MODE))
            return false;
        second.operation = TU_DISPLAY_TIMING_SET;
        if (ioctl(fd, TU_DISPLAY_TIMING_IOCTL, &second))
            return false;
        first.operation = TU_DISPLAY_TIMING_SET;
        if (ioctl(fd, TU_DISPLAY_TIMING_IOCTL, &first) != -1 || errno != ESTALE)
            return false;
        second = {TU_DISPLAY_TIMING_QUERY, 1, {}};
        first = {TU_DISPLAY_TIMING_QUERY, 0, {}};
        if (ioctl(fd, TU_DISPLAY_TIMING_IOCTL, &second) ||
            !(second.record.flags & TU_DISPLAY_CURRENT_MODE) ||
            ioctl(fd, TU_DISPLAY_TIMING_IOCTL, &first) ||
            (first.record.flags & TU_DISPLAY_CURRENT_MODE))
            return false;
        first.operation = TU_DISPLAY_TIMING_SET;
        return ioctl(fd, TU_DISPLAY_TIMING_IOCTL, &first) == 0;
    };
    const bool success = exercise();
    close(fd);
    return success;
}

volatile sig_atomic_t window_changes;

void window_changed(int) {
    window_changes = window_changes + 1;
}

// Use a separate session and VT so the interactive shell can still acquire
// its own controlling terminal. PTY geometry is independent of scanout.
bool qualify_console_resize() {
    const auto child = fork();
    if (child < 0)
        return false;
    if (!child) {
        if (tunix_rebind_display_terminal(0) != -1 || errno != EPERM ||
            tunix_start_display_terminal(0) != -1 || errno != EPERM || setsid() < 0)
            _exit(1);
        const int vt = open("/dev/tty1", O_RDWR | O_NOCTTY);
        if (vt < 0 || ioctl(vt, TIOCSCTTY, 0))
            _exit(2);
        struct sigaction action{};
        action.sa_handler = window_changed;
        sigemptyset(&action.sa_mask);
        if (sigaction(SIGWINCH, &action, nullptr))
            _exit(3);
        winsize original{}, other{7, 13, 0, 0}, got{};
        int master, slave;
        if (ioctl(vt, TIOCGWINSZ, &original) || original.ws_row < 2 || original.ws_col < 2 ||
            openpty(&master, &slave, nullptr, nullptr, &other))
            _exit(4);
        dprintf(1, "console-test: viewport %u columns %u rows\n", unsigned(original.ws_col),
                unsigned(original.ws_row));
        auto smaller = original;
        --smaller.ws_row;
        --smaller.ws_col;
        if (ioctl(vt, TIOCSWINSZ, &smaller) || !window_changes || ioctl(vt, TIOCGWINSZ, &got) ||
            got.ws_row != smaller.ws_row || got.ws_col != smaller.ws_col)
            _exit(5);
        const auto signals = window_changes;
        if (ioctl(vt, TIOCSWINSZ, &smaller) || window_changes != signals ||
            ioctl(slave, TIOCGWINSZ, &got) || got.ws_row != other.ws_row ||
            got.ws_col != other.ws_col || ioctl(vt, TIOCSWINSZ, &original) ||
            window_changes != signals + 1)
            _exit(6);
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
