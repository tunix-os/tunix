#include <kernel/service_instance.hpp>
#include <cassert>
#include <cstdio>

using namespace kernel::service_instance;

int main() {
    Ledger ledger, foreign;
    Lease init, first, second, third;
    assert(!ledger.reserve(init, Role::none, 1, 1));
    assert(!ledger.reserve(init, Role(3), 1, 1));
    assert(!ledger.reserve(init, Role::init, 0, 1));
    assert(!ledger.reserve(init, Role::init, 1, 0));
    assert(ledger.reserve(init, Role::init, 1, 1));
    assert(!ledger.reserve(init, Role::init, 1, 1));
    assert(!ledger.reserve(third, Role::init, 2, 1));
    assert(ledger.role(init, 1, 1) == Role::none);
    assert(!foreign.activate(init, 1, 1) && !foreign.reclaim(init));
    assert(!ledger.activate(init, 2, 1) && !ledger.activate(init, 1, 2));
    assert(ledger.activate(init, 1, 1));
    assert(!ledger.activate(init, 1, 1) && !ledger.reclaim(init));
    assert(ledger.role(init, 1, 1) == Role::init);
    assert(ledger.role(init, 2, 1) == Role::none);
    assert(ledger.role(init, 1, 2) == Role::none);
    assert(foreign.role(init, 1, 1) == Role::none);
    foreign.revoke(init);
    assert(ledger.role(init, 1, 1) == Role::init);

    for (uint64_t round = 1; round != 4096; ++round) {
        assert(ledger.reserve(first, Role::edu_driver, 10, round));
        assert(ledger.reserve(second, Role::edu_driver, 11, round));
        assert(!ledger.reserve(third, Role::edu_driver, 12, round));
        assert(ledger.activate(first, 10, round));
        ledger.revoke(first);
        assert(ledger.role(first, 10, round) == Role::none);
        assert(!ledger.activate(first, 10, round));
        assert(!ledger.reserve(third, Role::edu_driver, 12, round));
        // Preparation rollback and closed active-instance reclamation are
        // distinct paths, and neither can release another ledger's charge.
        assert(ledger.reclaim(second));
        assert(ledger.reserve(third, Role::edu_driver, 12, round));
        assert(ledger.reclaim(first));
        assert(ledger.reclaim(first));
        ledger.revoke(third);
        assert(!ledger.activate(third, 12, round));
        assert(ledger.reclaim(third));
    }
    ledger.revoke(init);
    assert(ledger.role(init, 1, 1) == Role::none);
    assert(!ledger.reserve(first, Role::init, 2, 1));
    assert(ledger.reclaim(init));
    assert(ledger.reserve(first, Role::init, UINT64_MAX, UINT64_MAX));
    assert(ledger.activate(first, UINT64_MAX, UINT64_MAX));
    assert(ledger.role(first, 1, 1) == Role::none);
    ledger.revoke(first);
    assert(ledger.reclaim(first));
    puts("service-instance: preparation, binding, revocation and retained-slot accounting passed");
}
