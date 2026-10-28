#pragma once
#include <kernel/fat32.hpp>

namespace kernel::fat32 {
struct MutationWorkspace {
    struct Page {
        uint32_t number;
        bool dirty;
        uint8_t data[4096];
    } pages[64];

    unsigned used = 0;
};

// Externally serialized, exclusively owned volume. Prepared changes publish
// together to the coherent cache; errors after publication poison the volume.
class Mutator {
public:
    long open(partition::Writer, MutationWorkspace&);
    long sync();
    long close();

    const Volume& volume() const {
        return volume_;
    }

    long write(Entry&, uint64_t, const void*, size_t, uint64_t now);
    long truncate(Entry&, uint32_t, uint64_t now);
    long create(Entry& parent, const char*, bool directory, uint64_t now, Entry&);
    long unlink(const Entry& parent, Entry&, bool directory, uint64_t now);
    long rename(const Entry& from, Entry& source, Entry& to, const char*, Entry& replaced,
                uint64_t now);
    long drop(Entry&);

private:
    class Edit;
    Volume volume_;
    partition::Writer writer_{};
    MutationWorkspace* work_ = nullptr;
    uint32_t free_ = 0, hint_ = 2;
    uint16_t info_ = 0, backup_info_ = 0;
    long failure_ = 0;
    bool mounted_ = false, active_ = false;
    long fail(long);
    long read(uint64_t, void*, size_t) const;
    long patch(uint64_t, const void*, size_t);
    long commit();
    long fat(uint32_t, uint32_t&) const;
    long set_fat(uint32_t, uint32_t);
    long allocate(uint32_t&);
    long free_cluster(uint32_t);
    long cluster_at(uint32_t, uint32_t, uint32_t&) const;
    long slot(const Entry&, uint32_t, uint64_t&) const;
    long store(const Entry&, uint64_t now);
    long erase(const Entry&);
    long empty(const Entry&) const;
    long add(Entry&, const char*, Entry&, uint64_t now);
    long info();
};
}
