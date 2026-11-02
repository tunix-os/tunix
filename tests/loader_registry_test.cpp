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
    uint64_t handles[Registry::handle_capacity];
    for (auto& token : handles)
        assert((token = full.open(permanent, 1)));
    assert(!full.open(permanent, 1));
    for (auto token : handles)
        assert(full.close(token));
    assert(full.begin_finalize(1) == -1);
    assert(full.open(permanent, 1) > handles[Registry::handle_capacity - 1]);
    for (unsigned i = 1; i < Registry::capacity; ++i)
        assert(full.reserve(1) == int(i));
    assert(full.reserve(1) == -1);
    puts(
        "loader registry: references, dependency order, TLS pins, stale handles and quotas passed");
}
