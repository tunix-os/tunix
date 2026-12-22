// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/fair_ledger.hpp>
#include <kernel/fair_policy.hpp>
#include <cassert>
#include <cstdio>
#include <random>
#include <vector>

using namespace kernel::sched;

void oracle() {
    std::mt19937_64 random(0x9fd235);
    std::vector<FairLedgerNode> nodes(512);
    std::vector<bool> active(nodes.size()), present(nodes.size());
    FairLedger ledger;
    for (unsigned step = 0; step < 100000; ++step) {
        const auto index = random() % nodes.size();
        auto& n = nodes[index];
        if (present[index]) {
            ledger.remove(n);
            present[index] = false;
        } else {
            n.runtime = int64_t(random() % 100000) - 50000;
            n.deadline = n.runtime + random() % 1000;
            n.weight = 1 + random() % 65536;
            n.active = active[index] = true;
            n.delayed = random() % 4 != 0;
            present[index] = true;
            ledger.insert(n);
        }
        if (!(step % 7)) {
            // Independent sequential minimum-removal definition. Integer cross
            // multiplication preserves exact rational eligibility at every step.
            for (;;) {
                __int128 sum = 0;
                uint64_t weight = 0;
                size_t first = nodes.size();
                for (size_t i = 0; i < nodes.size(); ++i) {
                    if (!present[i] || !active[i])
                        continue;
                    sum += nodes[i].runtime * nodes[i].weight;
                    weight += nodes[i].weight;
                    if (nodes[i].delayed &&
                        (first == nodes.size() || nodes[i].runtime < nodes[first].runtime))
                        first = i;
                }
                if (first == nodes.size() || nodes[first].runtime * weight > sum)
                    break;
                active[first] = false;
            }
            size_t visited;
            ledger.prune(&visited);
            assert(visited <= 32);
        }
        FairAggregate expected;
        for (size_t i = 0; i < nodes.size(); ++i) {
            if (!present[i])
                continue;
            assert(FairLedger::active(nodes[i]) == active[i]);
            if (active[i]) {
                expected.sum += nodes[i].runtime * nodes[i].weight;
                expected.weight += nodes[i].weight;
                ++expected.count;
            }
        }
        const auto actual = ledger.total();
        assert(actual.sum == expected.sum && actual.weight == expected.weight &&
               actual.count == expected.count);
    }
    for (size_t i = 0; i < nodes.size(); ++i)
        if (present[i])
            ledger.remove(nodes[i]);
    assert(ledger.total().count == 0);
}

void storm() {
    std::vector<FairLedgerNode> nodes(65536);
    FairLedger ledger;
    for (size_t i = 0; i < nodes.size(); ++i) {
        auto& n = nodes[i];
        n.runtime = n.deadline = i;
        n.weight = 65536;
        n.delayed = true;
        ledger.insert(n);
    }
    size_t visited;
    ledger.prune(&visited);
    assert(ledger.total().count == 0 && visited <= 64);
    for (auto& n : nodes) {
        assert(!FairLedger::active(n));
        ledger.remove(n);
        n.active = true;
        n.delayed = false;
        n.runtime = -100;
        ledger.insert(n); // Wake/reuse after a lazy ancestor clear.
    }
    assert(ledger.total().count == nodes.size());
    for (auto& n : nodes)
        ledger.remove(n);
    std::printf("PASS: 65536 delayed debts cleared in %zu tree visits\n", visited);
}

void population() {
    std::vector<FairTask> tasks(65536);
    FairPolicy policy;
    for (size_t i = 0; i < tasks.size(); ++i)
        assert(tasks[i].initialize(i + 1, 65536, 1000000) && policy.admit(tasks[i], 0));
    assert(policy.accounted() == tasks.size());
    FairTask* current;
    assert(policy.begin(0, current) && current == &tasks[0]);
    assert(policy.stop(1000, FairStop::blocked));
    assert(policy.rebase());
    assert(policy.wake(tasks[0], 1000));
    for (auto& task : tasks)
        assert(policy.retire(task, 1000));
    assert(!policy.owned() && !policy.accounted());
}

int main() {
    oracle();
    storm();
    population();
    std::puts("PASS: aggregate debt oracle, lazy retirement, 65536 H1 members and epochs");
}
