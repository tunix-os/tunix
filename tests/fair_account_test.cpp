// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/fair_account.hpp>
#include <cassert>
#include <cstdio>
#include <cstring>
#include <iostream>
#include <string>
#include <tuple>
#include <vector>

using namespace kernel::sched;

auto state(const FairEntity& e) {
    return std::tuple(e.runtime(), e.deadline(), e.weight(), e.remainder(), e.remaining(),
                      e.request(), e.attached());
}

// Batched operations/snapshots let the independent Python rational oracle
// exercise the actual freestanding ledger, including its x86 division helper.
int oracle() {
    FairAccount domains[2];
    FairEntity entities[32];
    int owner[32];
    for (auto& value : owner)
        value = -1;
    std::string command;
    while (std::cin >> command) {
        unsigned id;
        uint64_t value;
        if (command == "snapshot") {
            for (unsigned i = 0; i < 32; ++i) {
                if (owner[i] < 0)
                    continue;
                auto& e = entities[i];
                auto& domain = domains[owner[i]];
                int64_t lag;
                uint64_t event;
                if (!domain.lag(e, lag) || !domain.eligibility_after(e, event))
                    return 2;
                std::cout << i << ' ' << owner[i] << ' ' << e.runtime() << ' ' << e.deadline()
                          << ' ' << e.remainder() << ' ' << e.remaining() << ' ' << e.weight()
                          << ' ' << lag << ' ' << domain.virtual_time() << ' ' << domain.eligible(e)
                          << ' ' << event << '\n';
            }
            std::cout << "end\n";
            continue;
        }
        if (!(std::cin >> id) || id >= 32)
            return 2;
        auto& e = entities[id];
        if (command == "init") {
            unsigned weight;
            if (!(std::cin >> weight >> value) || !e.initialize(weight, value))
                return 2;
        } else if (command == "attach") {
            unsigned domain;
            int64_t lag;
            if (!(std::cin >> domain >> lag) || domain >= 2 || !domains[domain].attach(e, lag))
                return 2;
            owner[id] = int(domain);
        } else {
            if (owner[id] < 0)
                return 2;
            auto& domain = domains[owner[id]];
            if (command == "remove") {
                if (!domain.remove(e))
                    return 2;
                owner[id] = -1;
            } else if (command == "rebase") {
                int64_t offset;
                if (!domain.rebase(offset))
                    return 2;
            } else {
                if (!(std::cin >> value))
                    return 2;
                bool success = false;
                if (command == "charge")
                    success = domain.charge(e, value);
                else if (command == "weight" && value <= UINT32_MAX)
                    success = domain.reweight(e, uint32_t(value));
                else if (command == "request")
                    success = domain.request_length(e, value);
                if (!success)
                    return 2;
            }
        }
    }
    for (unsigned i = 0; i < 32; ++i)
        if (owner[i] >= 0)
            assert(domains[owner[i]].remove(entities[i]));
    return std::cin.eof() ? 0 : 2;
}

void failure_and_lifetime() {
    FairAccount domain, wrong;
    FairEntity a, b;
    assert(!domain.attach(a));
    assert(!a.initialize(0, 1) && !a.initialize(FairAccount::maximum_weight + 1, 1));
    assert(!a.initialize(1, 0) && !a.initialize(1, UINT64_MAX));
    assert(a.initialize(1, 100) && b.initialize(1, 100));
    assert(domain.attach(a) && domain.attach(b));
    auto before = state(a);
    assert(!a.initialize(2, 200) && !domain.attach(a) && !wrong.attach(a));
    assert(!wrong.remove(a) && !wrong.charge(a, 1) && !wrong.reweight(a, 4));
    assert(!domain.reweight(a, 0) && !domain.request_length(a, 0));
    assert(!domain.charge(a, UINT64_MAX)); // Guard the DIV quotient, before #DE.
    assert(!domain.charge(a, uint64_t(FairAccount::coordinate_limit / FairAccount::scale)));
    assert(state(a) == before && domain.virtual_time() == 0);
    assert(domain.remove(a) && domain.remove(b));
    assert(!domain.remove(a) && domain.count() == 0 && domain.weight() == 0);
    assert(domain.attach(a, INT64_MIN)); // Explicit empty-destination normalization.
    int64_t lag;
    assert(domain.lag(a, lag) && lag == 0);
    before = state(b);
    assert(!domain.attach(b, INT64_MAX)); // Coordinate overflow is transactional.
    assert(state(b) == before && domain.count() == 1);
    assert(domain.remove(a));
}

void split_service_and_renewal() {
    FairAccount domains[2];
    FairEntity a[2], competitor[2];
    for (unsigned i = 0; i < 2; ++i) {
        assert(a[i].initialize(65521, 100));
        assert(competitor[i].initialize(13, 100));
        assert(domains[i].attach(a[i]) && domains[i].attach(competitor[i]));
    }
    assert(domains[0].charge(a[0], 100003));
    for (unsigned i = 0; i < 100003; ++i)
        assert(domains[1].charge(a[1], 1));
    assert(state(a[0]) == state(a[1]));
    assert(a[0].remaining() == 97);
    for (unsigned i = 0; i < 2; ++i) {
        const auto deadline = a[i].deadline();
        assert(domains[i].request_length(a[i], 7));
        assert(a[i].remaining() == 97 && a[i].deadline() == deadline);
        assert(domains[i].charge(a[i], 100));
        assert(a[i].remaining() == 4);
        assert(domains[i].remove(a[i]) && domains[i].remove(competitor[i]));
    }
}

void sole_runner_and_rebase() {
    FairAccount domain;
    FairEntity a, b;
    assert(a.initialize(65521, 97) && b.initialize(1, 97));
    assert(domain.attach(a));
    assert(domain.charge(a, UINT64_MAX));
    assert(a.runtime() == 0 && domain.virtual_time() == 0);
    assert(a.remaining() == 97 - (UINT64_MAX - 97) % 97);
    const auto carried = a.remainder();
    assert(domain.reweight(a, 1));
    assert(a.remainder() == 0 && a.runtime() == carried);
    assert(domain.attach(b));
    assert(domain.charge(a, 1000000000000ull));
    int64_t before_a, before_b, after, offset;
    assert(domain.lag(a, before_a) && domain.lag(b, before_b));
    const auto spacing = a.runtime() - b.runtime();
    const auto request_end = a.deadline() - a.runtime();
    assert(domain.rebase(offset) && offset > 0 && domain.virtual_time() == 0);
    assert(domain.lag(a, after) && after == before_a);
    assert(domain.lag(b, after) && after == before_b);
    assert(a.runtime() - b.runtime() == spacing);
    assert(a.deadline() - a.runtime() == request_end);
    assert(domain.remove(a) && domain.remove(b));
}

void crossing_and_capacity() {
    FairAccount domain;
    FairEntity a, b;
    assert(a.initialize(65521, 1000) && b.initialize(65536, 1000));
    assert(domain.attach(a) && domain.attach(b));
    assert(domain.charge(a, 143));
    uint64_t event;
    assert(!domain.eligible(a) && domain.eligible(b));
    assert(domain.eligibility_after(a, event) && event > 0);
    assert(domain.charge(b, event) && domain.eligible(a));
    assert(domain.remove(a) && domain.remove(b));

    std::vector<FairEntity> entities(FairAccount::maximum_members + 1);
    for (size_t i = 0; i < entities.size(); ++i) {
        assert(entities[i].initialize(FairAccount::maximum_weight, 1));
        assert(domain.attach(entities[i]) == (i < FairAccount::maximum_members));
    }
    assert(domain.weight() == uint64_t(FairAccount::maximum_members) * FairAccount::maximum_weight);
    for (auto& e : entities)
        if (e.attached())
            assert(domain.remove(e));
}

void migration_and_rebase_failure() {
    FairAccount source, destination;
    FairEntity task, peer;
    assert(task.initialize(7, 1000000) && peer.initialize(11, 1000000));
    assert(source.attach(task) && source.attach(peer));
    assert(source.charge(task, 1));
    for (unsigned i = 0; i < 1000; ++i) {
        int64_t debt, normalized;
        const auto budget = task.remaining();
        const auto remainder = task.remainder();
        assert(source.lag(task, debt) && debt <= 0);
        assert(source.remove(task) && destination.attach(task, debt));
        assert(destination.lag(task, normalized) && normalized == 0);
        assert(task.remaining() == budget && task.remainder() == remainder);
        assert(destination.charge(task, 1));
        assert(destination.remove(task) && source.attach(task, 0));
        assert(source.charge(task, 1));
    }
    assert(task.remaining() == 1000000 - 2001);
    assert(source.remove(task) && source.remove(peer));

    FairEntity a, b, heavy;
    assert(a.initialize(1, 1) && b.initialize(1, 1) && heavy.initialize(65536, 1));
    assert(source.attach(a));
    assert(source.attach(b, FairAccount::coordinate_limit / 2));
    assert(source.attach(heavy, -2 * FairAccount::coordinate_limit));
    auto before_a = state(a), before_b = state(b), before_heavy = state(heavy);
    const auto before_clock = source.virtual_time();
    int64_t offset = 123;
    assert(!source.rebase(offset)); // Translating cannot repair excessive spread.
    assert(offset == 123 && before_clock == source.virtual_time());
    assert(state(a) == before_a && state(b) == before_b && state(heavy) == before_heavy);
    assert(source.remove(a) && source.remove(b) && source.remove(heavy));
}

void signed_rounding_and_export_bounds() {
    FairAccount domain;
    FairEntity a, b;
    assert(a.initialize(1, 1) && b.initialize(2, 1));
    assert(domain.attach(a) && domain.attach(b, 1));
    // Mean -2/3 must floor to -1, not truncate toward zero and admit a.
    assert(a.runtime() == 0 && b.runtime() == -1);
    assert(domain.virtual_time() == -1 && !domain.eligible(a) && domain.eligible(b));
    int64_t lag;
    assert(domain.lag(a, lag) && lag == -1);
    assert(domain.remove(a) && domain.remove(b));
    assert(a.initialize(65536, 1) && b.initialize(65536, 1));
    assert(domain.attach(a) && domain.attach(b));
    assert(domain.charge(a, 1000000000000000ull));
    lag = 123;
    assert(!domain.lag(a, lag) && lag == 123);
    assert(domain.remove(a) && domain.remove(b));
}

int main(int argc, char** argv) {
    if (argc == 2 && !std::strcmp(argv[1], "--oracle"))
        return oracle();
    failure_and_lifetime();
    split_service_and_renewal();
    sole_runner_and_rebase();
    crossing_and_capacity();
    migration_and_rebase_failure();
    signed_rounding_and_export_bounds();
    puts("Fair accounting: carried service, late events, bounds, rebasing and membership passed");
}
