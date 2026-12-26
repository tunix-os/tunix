// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

// Private to the disposable disk-exec fixture. Only native init can move
// UTC. Synchronize on an armed timer, step forwards, then restore the epoch
// and check cancellation on the return step too.
static void linux_clock_test() {
    int markers[2];
    check(!pipe(markers), "Linux timer pipe");
    auto pid = fork();
    if (!pid) {
        close(markers[0]);
        check(dup2(markers[1], 1) == 1 && !close(markers[1]) && !setgid(1001) && !setuid(1001),
              "Linux timer credentials");
        execl("/mnt/linux-run", "linux-run", "--runtime", "/mnt/linux-root", "--",
              "/usr/bin/python3.13", "-I", "-B", "/guest_clock.py", static_cast<char*>(nullptr));
        _exit(127);
    }
    check(pid > 0 && !close(markers[1]), "Linux timer worker");
    constexpr int steps[]{180, -180};
    for (int delta : steps) {
        pollfd poller{markers[0], POLLIN, 0};
        char signal;
        timespec wall;
        check(poll(&poller, 1, 10000) == 1 && read(markers[0], &signal, 1) == 1 &&
                  signal == '!' && !clock_gettime(CLOCK_REALTIME, &wall), "Linux UTC armed");
        wall.tv_sec += delta;
        check(!clock_settime(CLOCK_REALTIME, &wall), "Linux UTC step");
    }
    close(markers[0]);
    int status = -1;
    check(waitpid(pid, &status, 0) == pid && !status, "Linux timerfd step");
    print("Linux workers: absolute UTC rebase, cancellation and relative timers passed\n");
}

static void linux_worker_tests(int scope) {
    linux_clock_test();
    // These measurements come only from a disposable test disk prepared by
    // the host harness. Ordinary init never approves package-supplied policy.
    char digest[65]{};
    const int candidate = open("/mnt/linux-root/candidate", O_RDONLY);
    const auto approval = [&](const char* option) {
        const auto admin = fork();
        if (!admin) {
            execl("/mnt/linux-run", "linux-run", option, digest, static_cast<char*>(nullptr));
            _exit(127);
        }
        int status;
        check(admin > 0 && waitpid(admin, &status, 0) == admin && !status, option);
    };
    if (candidate >= 0) {
        check(read(candidate, digest, 64) == 64 && !close(candidate), "Linux qualification input");
        approval("--approve");
    }
    // Give the fixture an isolated loopback upstream. Only PID 1 can set
    // resolver policy. Workers receive the ordinary query-only interface.
    const int dns = tunix_network_management_open(TUNIX_NET_INSPECT | TUNIX_NET_CONFIGURE);
    tunix_net_message policy{};
    policy.version = TUNIX_NET_VERSION;
    policy.size = sizeof(policy);
    policy.operation = TU_NET_RESOLVER;
    check(dns >= 0 && !tunix_network_management(dns, &policy), "Linux fixture DNS policy");
    const auto saved = policy.resolver;
    policy.resolver.operation = 1;
    policy.resolver.count = 1;
    memset(policy.resolver.servers, 0, sizeof(policy.resolver.servers));
    policy.resolver.servers[0] = {0x7f000001, 5353, 0, 1, 1};
    check(!tunix_network_management(dns, &policy), "Linux fixture DNS upstream");
    // Exercise the normal privileged view factory outside the worker.
    // Only the test child inherits that view. The native init keeps its own.
    const auto child = fork();
    if (!child) {
        const auto view = tunix_namespace_compat(scope);
        check(view >= 0 && !tunix_namespace_enter(view), "Linux fixture compatibility view");
        close(view);
        disk_exec_tests();
        _exit(0);
    }
    int result;
    check(child > 0 && waitpid(child, &result, 0) == child && !result, "Linux fixture launch");
    if (candidate >= 0) {
        approval("--withdraw");
        const auto probe = fork();
        if (!probe) {
            check(!setgid(1001) && !setuid(1001), "Linux withdrawal credentials");
            execl("/mnt/linux-run", "linux-run", "--runtime", "/mnt/linux-root",
                  "--qualified", "--", "/usr/bin/python3.13", "-I", "-B", "-c", "exit(0)",
                  static_cast<char*>(nullptr));
            _exit(127);
        }
        check(probe > 0 && waitpid(probe, &result, 0) == probe && result == (126 << 8),
              "Linux launch after withdrawal");
        print("LX extensions: withdrawal and status checks passed\n");
    }
    const auto generation = policy.resolver.generation;
    policy.resolver = saved;
    policy.resolver.generation = generation;
    policy.resolver.operation = 1;
    check(!tunix_network_management(dns, &policy), "Linux fixture DNS restore");
    close(dns);
}
