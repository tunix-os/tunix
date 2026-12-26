// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once

#include <stdio.h>
#include <pty.h>
#include <poll.h>
#include <stdlib.h>
#include <sys/un.h>
#include <unistd.h>
#include <time.h>
#include <tunix/capability.h>
#include <tunix/confinement.h>
#ifdef TUNIX_LX_BENCHMARK
#include "../../tests/lx/compare.hpp"
#endif

// Run from the non-root native disk fixture, which already holds fd 200.
// Neither that descriptor nor the native environment may leak to the worker.
namespace linux_worker_test {
inline int collect(int (&output)[2], int pid, const char* expected) {
    close(output[1]);
    int status = 0;
    if (waitpid(pid, &status, 0) != pid || status) {
        dprintf(1, "Linux worker: status %d\n", status);
        return 67;
    }
    char result[32]{};
    if (read(output[0], result, sizeof(result)) != ssize_t(strlen(expected)) ||
        strcmp(result, expected) || read(output[0], result, 1) || close(output[0]))
        return 68;
    return 0;
}

inline int static_launch(const char* program, bool standalone) {
    int output[2];
    if (pipe(output))
        return 108;
    const auto child = fork();
    if (!child) {
        close(output[0]);
        if (dup2(output[1], 1) != 1)
            _exit(109);
        close(output[1]);
        if (standalone)
            execl("/mnt/linux-run", "linux-run", "--standalone", program, "standalone",
                  static_cast<char*>(nullptr));
        else
            execl("/mnt/linux-run", "linux-run", "--runtime", "/mnt/linux-root", "--external",
                  "--children", "--", program, "mixed", static_cast<char*>(nullptr));
        _exit(110);
    }
    return collect(output, child, standalone ? "standalone" : "mixed catalog");
}

inline int launcher(bool filter, bool runtime = false) {
    // Use actual distribution binaries. Close the input writer before
    // forking so the filter must observe EOF after consuming this payload.
    constexpr char input_text[] = "read from a Tunix pipe\n";
    int output[2], input[2];
    if (pipe(output) || pipe(input) ||
        write(input[1], input_text, sizeof(input_text) - 1) != sizeof(input_text) - 1 ||
        close(input[1]))
        return 70;
    const auto child = fork();
    if (child < 0)
        return 71;
    if (!child) {
        close(output[0]);
        if (dup2(output[1], 1) != 1 || dup2(input[0], 0) != 0)
            _exit(72);
        close(output[1]);
        close(input[0]);
        if (runtime) {
            execl("/mnt/linux-run", "linux-run", "--runtime", "/mnt/linux-root", "--no-direct",
                  "--", "/usr/bin/echo", "tunix linux", static_cast<char*>(nullptr));
            _exit(73);
        }
        const char* path = filter ? "/mnt/linux/cat" : "/mnt/linux/echo";
        execl("/mnt/linux-run", "linux-run", "--interpreter", "/mnt/linux/ld.so", "--library",
              "/lib/libc.so.6", "/mnt/linux/libc.so.6", "--", path, filter ? "-" : "tunix linux",
              static_cast<char*>(nullptr));
        _exit(73);
    }
    close(input[0]);
    return collect(output, child, filter ? input_text : "tunix linux\n");
}

// Include the native supervisor, worker creation, loader, one checked write
// and both exits. Alternate order and discard a warm-up pair. Catalog mode
// also constructs the private filesystem. Neither case preloads the adapter.
inline int startup() {
    auto now = [] {
        timespec ts;
        if (clock_gettime(CLOCK_MONOTONIC, &ts))
            _exit(97);
        return uint64_t(ts.tv_sec) * 1000000000 + ts.tv_nsec;
    };
    constexpr unsigned rounds = 9;
    uint64_t ns[2][rounds]{};
    for (unsigned i = 0; i <= rounds; ++i)
        for (unsigned j = 0; j < 2; ++j) {
            const auto mode = (i + j) & 1;
            const auto start = now();
            if (auto error = launcher(false, mode != 0))
                return error;
            auto elapsed = now() - start;
            if (i == 0)
                continue;
            unsigned index = i - 1;
            while (index && elapsed < ns[mode][index - 1]) {
                ns[mode][index] = ns[mode][index - 1];
                --index;
            }
            ns[mode][index] = elapsed;
        }
    dprintf(1, "LX startup: explicit=%lu runtime=%lu ns/launch\n", ns[0][rounds / 2],
            ns[1][rounds / 2]);
    return 0;
}

inline int terminal(bool control) {
    int master, slave;
    if (openpty(&master, &slave, nullptr, nullptr, nullptr))
        return 92;
    const auto pid = fork();
    if (!pid) {
        if (dup2(slave, 0) || dup2(slave, 1) != 1)
            _exit(125);
        close(slave);
        close(master);
        execl("/mnt/linux-run", "linux-run", "--runtime", "/mnt/linux-root",
              control ? "--tty" : "--", "/usr/bin/python3.13", "-I", "-B", "/guest_pty.py",
              control ? "control" : "read", static_cast<char*>(nullptr));
        _exit(127);
    }
    int status = -1;
    if (pid < 0 || waitpid(pid, &status, 0) != pid || status)
        return 93;
    if (control) {
        pollfd event{master, POLLIN, 0};
        char bytes[16]{};
        if (poll(&event, 1, 1000) != 1 || read(master, bytes, sizeof(bytes)) != 9 ||
            strcmp(bytes, "Linux PTY"))
            return 94;
    }
    close(slave);
    close(master);
    return 0;
}

// Exercise line editing and hand a visible command to a distribution Bash.
// Use printf substitutions so the PTY echo cannot satisfy the assertion.
inline int shell() {
    int master, slave;
    if (openpty(&master, &slave, nullptr, nullptr, nullptr))
        return 101;
    const auto pid = fork();
    if (!pid) {
        if (dup2(slave, 0) || dup2(slave, 1) != 1 || dup2(slave, 2) != 2)
            _exit(125);
        close(slave);
        close(master);
        execl("/mnt/linux-run", "linux-run", "--runtime", "/mnt/linux-root", "--tty", "--children",
              "--", "/usr/bin/bash", "--norc", "--noprofile", "-i", static_cast<char*>(nullptr));
        _exit(127);
    }
    close(slave);
    if (pid < 0)
        return 102;
    char text[1024]{};
    size_t used = 0;
    auto receive = [&](const char* needle) {
        while (!strstr(text, needle)) {
            pollfd event{master, POLLIN, 0};
            if (poll(&event, 1, 5000) != 1)
                return false;
            auto n = read(master, text + used, sizeof(text) - used - 1);
            if (n <= 0)
                return false;
            used += n;
        }
        return true;
    };
    constexpr char line[] = "printf 'Linux %s %s\\n' PTY bash; exit 0\n";
    if (!receive("$ ") || write(master, line, sizeof(line) - 1) != sizeof(line) - 1 ||
        !receive("Linux PTY bash")) {
        dprintf(1, "Linux PTY Bash: %s\n", text);
        close(master);
        return 103;
    }
    int status;
    if (waitpid(pid, &status, 0) != pid || status)
        return 104;
    close(master);
    dprintf(1, "Linux PTY: interactive Bash passed\n");
    return 0;
}

// An opt-in bus selector must resolve to the socket authorized at spawn.
// A listener at the same host pathname after unlink is a different peer.
inline int bus_selector() {
    constexpr sockaddr_un address{AF_UNIX, "/lib/lx-work/selector"};
    const auto listen_socket = [&]() {
        int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (fd < 0 || bind(fd, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) ||
            listen(fd, 1))
            return -1;
        return fd;
    };
    const int first = listen_socket();
    if (first < 0)
        return 95;
    const auto pid = fork();
    if (!pid) {
        if (setenv("DBUS_SESSION_BUS_ADDRESS", "unix:path=/lib/lx-work/selector", 1))
            _exit(126);
        execl("/mnt/linux-run", "linux-run", "--runtime", "/mnt/linux-root", "--session-bus", "--",
              "/usr/bin/python3.13", "-I", "-B", "/guest_selector.py", static_cast<char*>(nullptr));
        _exit(127);
    }
    pollfd pending{first, POLLIN, 0};
    if (pid < 0 || poll(&pending, 1, 8000) != 1)
        return 96;
    const int peer = accept(first, nullptr, nullptr);
    if (peer < 0 || unlink(address.sun_path) || close(first))
        return 97;
    const int second = listen_socket();
    if (second < 0 || write(peer, "!", 1) != 1)
        return 98;
    pending.fd = second;
    int status;
    if (waitpid(pid, &status, 0) != pid || status || poll(&pending, 1, 0) || close(peer) ||
        close(second) || unlink(address.sun_path))
        return 99;
    return 0;
}

inline int external(const char* scenario) {
    const auto pid = fork();
    if (!pid) {
        execl("/mnt/linux-run", "linux-run", "--runtime", "/mnt/linux-root", "--external",
              "--children", !strcmp(scenario, "denied") ? "--" : "--ipc", "/mnt/linux/ipc",
              scenario, static_cast<char*>(nullptr));
        _exit(127);
    }
    int status;
    return pid < 0 || waitpid(pid, &status, 0) != pid || status ? 100 : 0;
}

inline int performance(bool direct) {
    const auto pid = fork();
    if (!pid) {
#ifdef TUNIX_LX_BENCHMARK
        constexpr const char* comparison = "compare";
#else
        constexpr const char* comparison = nullptr;
#endif
        execl("/mnt/linux-run", "linux-run", "--runtime", "/mnt/linux-root", "--children",
              "--local", "--network", direct ? "--" : "--no-direct", "/usr/bin/lx-performance",
              direct ? comparison : "mediated", static_cast<char*>(nullptr));
        _exit(127);
    }
    int status = -1;
    if (pid < 0 || waitpid(pid, &status, 0) != pid || status) {
        dprintf(1, "Linux performance: status %d\n", status);
        return 96;
    }
    return 0;
}

enum class Suite { runtime, services, dns, packages, upstream };

inline int python(Suite suite) {
    const auto pid = fork();
    if (pid < 0)
        return 90;
    if (!pid) {
        if (suite == Suite::upstream) {
            execl("/mnt/linux-run", "linux-run", "--runtime", "/mnt/linux-root", "--network",
                  "--children", "--ipc", "--cwd", "/tmp", "--", "/usr/bin/python3.13", "-I", "-B",
                  "/guest_regression.py", static_cast<char*>(nullptr));
            _exit(127);
        }
        if (suite == Suite::packages) {
            execl("/mnt/linux-run", "linux-run", "--runtime", "/mnt/linux-root", "--children",
                  "--read-write", "/lib/lx-work", "/work", "--cwd", "/work", "--",
                  "/usr/bin/python3.13", "-I", "-B", "/guest_packages.py",
                  static_cast<char*>(nullptr));
            _exit(127);
        }
        if (suite == Suite::dns) {
            execl("/mnt/linux-run", "linux-run", "--runtime", "/mnt/linux-root", "--dns",
                  "--no-tmp", "--", "/usr/bin/python3.13", "-I", "-B", "/guest_dns.py",
                  static_cast<char*>(nullptr));
            _exit(127);
        }
        if (suite == Suite::services) {
            execl("/mnt/linux-run", "linux-run", "--runtime", "/mnt/linux-root", "--network",
                  "--compat", "--local", "--fd-passing", "--read-write", "/lib/lx-work", "/work",
                  "--", "/usr/bin/python3.13", "-I", "-B", "/guest_services.py",
                  static_cast<char*>(nullptr));
            _exit(127);
        }
        execl("/mnt/linux-run", "linux-run", "--runtime", "/mnt/linux-root", "--read-only",
              "/mnt/sub", "/input", "--children", "--ipc", "--", "/usr/bin/python3.13", "-I", "-B",
              "/guest_runtime.py", static_cast<char*>(nullptr));
        _exit(127);
    }
    int status = -1;
    if (waitpid(pid, &status, 0) != pid || status) {
        dprintf(1, "Linux CPython: status %d\n", status);
        return 91;
    }
    return 0;
}

inline int candidate_test() {
    if (access("/mnt/linux-root/candidate", R_OK))
        return 0;
    // Linux qualification does not change ordinary SHSTK admission. The
    // second control changes one member of an otherwise approved set.
    for (unsigned test = 0; test < 3; ++test) {
        const auto pid = fork();
        if (pid < 0)
            return 92;
        if (!pid) {
            if (!test)
                execl("/mnt/linux-run", "linux-run", "--runtime", "/mnt/linux-root", "--",
                      "/usr/bin/python3.13", "-I", "-B", "/guest_unmarked.py",
                      static_cast<char*>(nullptr));
            else if (test == 1)
                execl("/mnt/linux-run", "linux-run", "--runtime", "/mnt/linux-root", "--qualified",
                      "--library", "/unexpected.so", "/mnt/linux/test.so", "--",
                      "/usr/bin/python3.13", "-I", "-B", "/workload.py",
                      static_cast<char*>(nullptr));
            else
                execl("/mnt/linux-run", "linux-run", "--runtime", "/mnt/linux-root", "--qualified",
                      "--", "/usr/bin/python3.13", "-I", "-B", "/workload.py",
                      static_cast<char*>(nullptr));
            _exit(127);
        }
        int status;
        if (waitpid(pid, &status, 0) != pid || status != (test == 1 ? 126 << 8 : 0)) {
            dprintf(1, "Linux wheel test %u failed status %d\n", test, status);
            return 93;
        }
    }
    return 0;
}

inline int run() {
    int output[2];
    char program[] = "lx-static", option[] = "disk-test";
    char* args[] = {program, option, nullptr};
    char setting[] = "LX_TEST=1";
    char cet[] = "GLIBC_TUNABLES=glibc.cpu.hwcaps=SHSTK:glibc.cpu.x86_shstk=on";
    char search[] = "LD_LIBRARY_PATH=/lib";
    char* env[] = {setting, cet, search, nullptr};
    tunix_worker_fd channels[] = {{-1, 1, TU_RIGHT_WRITE}, {2, 2, TU_RIGHT_WRITE}};
    tunix_worker request{};
    request.version = TU_CONFINEMENT_VERSION;
    request.size = sizeof(request);
    request.flags = TU_WORKER_LINUX_X86_64;
    request.interpreter = request.mounts = -1;
    request.argv = args;
    request.environment = env;
    request.descriptors = channels;
    request.descriptor_count = 1;

    const int unmarked = open("/mnt/linux-unmarked", O_EXEC);
    const int linked = open("/mnt/linux/dynamic", O_EXEC);
    const int loader = open("/mnt/linux/ld.so", O_EXEC);
    if (unmarked < 0 || linked < 0 || loader < 0 || pipe(output))
        return 61;
    channels[0].source = output[1];

    request.executable = linked;
    request.allowed = TU_ALLOW_PATHS;
    if (tunix_worker_spawn(&request) != -1 || errno != EINVAL)
        return 62;
    request.allowed = 0;
    if (tunix_worker_spawn(&request) != -1 || errno != ENOEXEC)
        return 63; // No implicit lookup for the Linux interpreter.
    request.interpreter = unmarked;
    if (tunix_worker_spawn(&request) != -1 || errno != ENOEXEC)
        return 64;
    request.interpreter = -1;
    request.executable = unmarked;
    if (tunix_worker_spawn(&request) != -1 || errno != ENOEXEC)
        return 65;
    request.flags = 0;
    if (tunix_worker_spawn(&request) != -1 || errno != ENOEXEC)
        return 66; // The same source must remain inadmissible in native mode.
    request.flags = TU_WORKER_LINUX_X86_64;
    close(unmarked);

    // The same IBT-only executable runs in the Linux reference suite.
    // Its missing SHSTK bit must still fail here, with a valid interpreter.
    request.executable = open("/mnt/linux/runtime-branch", O_EXEC);
    request.interpreter = loader;
    if (request.executable < 0 || tunix_worker_spawn(&request) != -1 || errno != ENOEXEC)
        return 69;
    close(request.executable);
    request.interpreter = -1;

    const char* programs[] = {"/mnt/linux-static", "/mnt/linux-pie"};
    for (const auto* path : programs) {
        request.executable = open(path, O_EXEC);
        const auto child = tunix_worker_spawn(&request);
        if (child <= 0)
            return 74;
        close(request.executable);
        if (auto error = collect(output, child, "linux-glibc"))
            return error;
        if (pipe(output))
            return 75;
        channels[0].source = output[1];
    }
    tunix_worker_library sources[] = {
        {"/lib/libc.so.6", -1, 0},      {"/lib/libm.so.6", -1, 0}, {"/lib/libgcc_s.so.1", -1, 0},
        {"/lib/libstdc++.so.6", -1, 0}, {"/lib/test.so", -1, 0},   {"/lib/unmarked.so", -1, 0},
        {"/lib/libz.so.1", -1, 0},
    };
    for (auto& source : sources) {
        char filename[128];
        snprintf(filename, sizeof(filename), "/mnt/linux/%s", source.path + 5);
        source.source = open(filename, O_RDONLY | O_TUNIX_IMAGE_SOURCE);
        if (source.source < 0)
            return 76;
    }
    request.executable = linked;
    request.interpreter = loader;
    request.libraries = sources;
    request.library_count = sizeof(sources) / sizeof(*sources);
    request.descriptor_count = 2;
    const int full = sources[0].source;
    const int limited = dup(full);
    uint64_t rights;
    if (limited < 0 || tunix_fd_rights_get(limited, &rights) ||
        tunix_fd_rights_limit(limited, rights & ~uint64_t(TU_RIGHT_SEEK)))
        return 78;
    sources[0].source = limited;
    if (tunix_worker_spawn(&request) != -1 || errno != EPERM)
        return 79;
    close(limited);
    sources[0].source = full;
    const auto child = tunix_worker_spawn(&request);
    if (child <= 0)
        return 77;
    // Drop every supervisor reference before the worker reopens its plugin.
    for (const auto& source : sources)
        close(source.source);
    close(loader);
    close(linked);
    if (auto error = collect(output, child, "linux-glibc"))
        return error;
    if (auto error = startup())
        return error;
    if (auto error = launcher(true))
        return error;
    constexpr bool modes[] = {true, false};
    for (auto* path : programs)
        for (bool standalone : modes)
            if (auto error = static_launch(path, standalone))
                return error;
#ifdef TUNIX_LX_BENCHMARK
    // Keep the pthread lifetime separate from the remainder of the fixture.
    const auto control = fork();
    if (!control)
        _exit(lx_comparison::run("native"));
    int result = -1;
    if (control < 0 || waitpid(control, &result, 0) != control || result)
        return 107;
#endif
    if (int error = performance(true))
        return error;
    if (int error = performance(false))
        return error;
    if (int error = python(Suite::runtime))
        return error;
    if (int error = python(Suite::services))
        return error;
    if (int error = python(Suite::dns))
        return error;
    if (int error = python(Suite::packages))
        return error;
    if (!access("/mnt/linux-root/regressions", R_OK))
        if (int error = python(Suite::upstream))
            return error;
    if (int error = terminal(false))
        return error;
    if (int error = terminal(true))
        return error;
    if (int error = shell())
        return error;
    if (int error = bus_selector())
        return error;
    if (external("denied") || external("retire") || external("exercise"))
        return 100;
    return candidate_test();
}
}
