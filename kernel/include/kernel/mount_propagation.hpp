#pragma once
#include <stdint.h>

namespace kernel::vfs {
// Pure, externally serialized propagation graph. Tokens encode a slot plus a
// never-reused incarnation; they identify relationships, not authority.
// References are active attachment members plus downstream master edges and
// short construction owners. Detached Paths do not retain membership.
class PropagationGraph {
public:
    static constexpr unsigned capacity = 2048;

    struct State {
        uint64_t id = 0, master = 0;
        unsigned references = 0, members = 0;
        bool shared = false;
    };

    bool can_create(unsigned count) const;
    long create(bool shared, uint64_t master, uint64_t& result);
    long join(uint64_t);
    void leave(uint64_t);
    void release(uint64_t); // Release a construction owner, not an attachment.
    const State* get(uint64_t) const;
    bool receives(uint64_t destination, uint64_t origin) const;
    long make_shared(uint64_t);

    unsigned size() const {
        return used_;
    }

private:
    static constexpr unsigned slot_bits = 11;
    State groups_[capacity]{};
    uint64_t incarnation_ = 1;
    unsigned used_ = 0, hint_ = 0;
};
}
