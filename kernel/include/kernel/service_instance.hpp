#pragma once
#include <kernel/service_policy.hpp>

namespace kernel::service_instance {
using service_image::Role;
class Ledger;

// Embedded in a pinned process; never copied into fork children. The ledger
// owns the charge until explicit reclamation, including failed preparation,
// revoked images and retired-but-held processes. No destructor releases it.
class Lease {
public:
    Lease() = default;
    Lease(const Lease&) = delete;
    Lease& operator=(const Lease&) = delete;

    // The process adapter reserves before publication and reclaims only after
    // its final pin. Under that ownership rule this immutable membership test
    // needs no lock; active/closed state still belongs to the serialized ledger.
    bool held() const {
        return owner_ != nullptr;
    }

private:
    friend class Ledger;
    Ledger* owner_ = nullptr;
    const service_policy::Profile* profile_ = nullptr;
    uint64_t incarnation_ = 0, image_ = 0;
    bool active_ = false, closed_ = false;
};

// Caller serializes every method, including reads. Pure bounded control-plane
// state: no allocations, user pointers, hardware operations or implicit locks.
class Ledger {
public:
    Ledger() = default;
    Ledger(const Ledger&) = delete;
    Ledger& operator=(const Ledger&) = delete;
    bool reserve(Lease&, Role, uint64_t incarnation, uint64_t image);
    bool activate(Lease&, uint64_t incarnation, uint64_t image);
    Role role(const Lease&, uint64_t incarnation, uint64_t image) const;
    void revoke(Lease&);
    // Only after ALL resources owned by this instance are reclaimed. Stage 3
    // issues no device/endpoint authority; stage 4 must retain the lease while
    // grant or publication cleanup remains pending, including quarantine.
    bool reclaim(Lease&);

private:
    uint32_t retained_[2]{};
};
}
