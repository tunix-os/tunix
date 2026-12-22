// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "../userspace/services/user/sudo_cache.hpp"
#include "../userspace/services/user/config.hpp"
#include "../userspace/services/user/rate_windows.hpp"
#include "../userspace/services/control_runtime.hpp"
#include <assert.h>
#include <errno.h>
#include <string.h>
#include <stdio.h>
#include <string>

int main() {
    using service::users::Config;
    Config config;
    assert(config.workers == 2 && config.password_cost == 5);
    const char* valid =
        "# bounded startup policy\nworkers=4\npassword_cost=7\n"
        "attempts=1\ndenied_delay_ms=100\nconversation_timeout_ms=300000\nrate_window_ms=1000\n";
    assert(!config.parse(valid, strlen(valid)));
    assert(config.workers == 4 && config.password_cost == 7 && config.attempts == 1 &&
           config.denied_delay == 100000000 && config.conversation_timeout == 300000000000 &&
           config.rate_window == 1000000000);
    const char* invalid[]{"workers=0\n",
                          "password_cost=8\n",
                          "password_cost=2\n",
                          "workers=3\nworkers=4\n",
                          "workers=3\nunknown=1\n",
                          "workers=-1\n",
                          "workers=3x\n",
                          "workers=\n",
                          "denied_delay_ms=0\n",
                          "rate_window_ms=999\n",
                          "workers=9999999999999999999999999\n"};
    for (const char* text : invalid) {
        assert(config.parse(text, strlen(text)) == EINVAL);
        assert(config.workers == 4 && config.password_cost == 7); // No partial publication.
    }
    const char nul[]{'w', 'o', 'r', 'k', 'e', 'r', 's', '=', '2', 0, '\n'};
    assert(config.parse(nul, sizeof(nul)) == EINVAL);
    assert(!config.parse("workers=1\r\n", 11) && config.workers == 1);
    const auto large = "#" + std::string(5000, 'x') + "\nworkers=8\n";
    assert(!config.parse(large.data(), large.size()) && config.workers == 8);

    assert(config.sudo_timeout == 300000000000);
    const char timeout[] = "sudo_timeout_ms=0\n";
    assert(!config.parse(timeout, sizeof(timeout) - 1) && !config.sudo_timeout);

    service::users::SudoCache cache;
    tunix_account_review peer{};
    peer.login = 1;
    peer.uid = 1001;
    for (unsigned i = 1; i <= 4096; ++i) {
        peer.session = i;
        assert(!cache.current(peer, 1, i));
        cache.remember(peer, 1, i, 5000);
    }
    ++peer.foreground;
    assert(cache.current(peer, 1, 4097) == 9096 && cache.deadline() == 5001);
    assert(!cache.current(peer, 2, 4097));
    ++peer.login;
    assert(!cache.current(peer, 1, 4097));
    --peer.login;
    ++peer.uid;
    assert(!cache.current(peer, 1, 4097));
    cache.remember(peer, 1, 4098, 5000);
    --peer.uid;
    cache.forget(peer, false);
    assert(!cache.current(peer, 1, 4099));
    peer.session = 2;
    cache.remember(peer, 1, 4100, 5000);
    assert(cache.current(peer, 1, 6000));
    cache.forget(peer, true);
    assert(!cache.current(peer, 1, 6001));
    ++peer.uid;
    peer.session = 4096;
    assert(cache.current(peer, 1, 9097));
    assert(!cache.current(peer, 1, 9098));
    cache.remember(peer, 1, 9099, 0);
    assert(!cache.current(peer, 1, 9100) && cache.deadline() == UINT64_MAX);

    service::users::RateWindows rates;
    for (uint32_t uid = 1; uid <= 128; ++uid)
        assert(rates.admit(uid, uid, 1000, 1));
    for (uint32_t uid = 1; uid <= 128; ++uid)
        assert(!rates.admit(uid, 999, 1000, 1));
    assert(rates.deadline() == 1001 && rates.admit(1, 1001, 1000, 1));
    assert(!rates.admit(2, 1001, 1000, 1));
    rates.expire(1128);
    assert(rates.deadline() == 2001);
    rates.expire(2001);
    assert(rates.deadline() == UINT64_MAX);

    struct Entry {
        Entry* next_job = nullptr;
        Entry** job_link = nullptr;
    } a, b, c;

    service::control::Jobs<Entry> jobs;
    jobs.push(a);
    jobs.push(b);
    jobs.push(c);
    jobs.remove(b);
    jobs.remove(c);
    jobs.push(b);
    assert(jobs.pop() == &a && jobs.pop() == &b && jobs.empty());
    jobs.push(c);
    jobs.remove(c);
    assert(jobs.empty());
    puts("user-config: growing configuration, UID windows and queue cancellation passed");
}
