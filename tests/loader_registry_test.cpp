#include "../userspace/ldso/registry.hpp"
#include <cassert>
#include <cstdio>
using tunix::loader::Registry;

int main() {
    Registry r;
    auto library = r.reserve(1), dependency = r.reserve(1);
    assert(library == 0 && dependency == 1 && r.depend(library, dependency));
    assert(r.acyclic() && r.begin_finalize(2) == -1);
    r.module(dependency).phase = Registry::Phase::initializing;
    assert(r.ready(dependency));
    r.module(library).phase = Registry::Phase::initializing;
    assert(!r.open(library, 2));
    auto recursive = r.open(library, 1);
    assert(recursive && r.ready(library));
    auto h = r.open(library, 2);
    assert(h && h != recursive && r.lookup(h) == library);
    assert(r.close(recursive) && !r.close(recursive));
    assert(r.pin_tls(library) && r.close(h));
    assert(r.begin_finalize(2) == -1);
    const auto identity = r.module(library).identity;
    assert(!r.unpin_tls(library, identity + 1));
    assert(r.unpin_tls(library, identity));
    assert(r.begin_finalize(2) == library);
    assert(!r.open(library, 2) && r.begin_finalize(2) == -1);
    assert(r.retire(library, identity));
    assert(r.begin_finalize(2) == dependency);
    assert(r.retire(dependency, r.module(dependency).identity));
    assert(r.reserve(3) == library && r.module(library).identity != identity);
    assert(r.lookup(h) == -1 && !r.retire(library, identity));
    assert(r.reserve(3) == dependency && r.depend(library, dependency));
    assert(r.depend(dependency, library) && !r.acyclic());
    Registry full;
    int permanent = full.reserve(1, true);
    full.module(permanent).phase = Registry::Phase::initializing;
    assert(full.ready(permanent));
    constexpr unsigned count = 600;
    uint64_t handles[count];
    for (auto& token : handles)
        assert((token = full.open(permanent, 1)));
    assert(full.module(permanent).references == count);
    for (unsigned i = 0; i < count; ++i) {
        const auto token = handles[(i * 31) % count];
        assert(full.lookup(token) == permanent && full.close(token) && full.lookup(token) == -1);
    }
    assert(!full.module(permanent).references);
    assert(full.begin_finalize(1) == -1);
    const auto reopened = full.open(permanent, 1);
    assert(reopened > handles[count - 1] && full.close(reopened));
    for (unsigned i = 1; i < Registry::capacity; ++i)
        assert(full.reserve(1) == int(i));
    assert(full.reserve(1) == -1);
    puts(
        "loader registry: references, dependency order, TLS pins, stale handles and quotas passed");
}
