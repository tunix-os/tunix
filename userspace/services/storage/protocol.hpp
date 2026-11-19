#pragma once
#include <tunix/storage_service.h>
#include <stddef.h>

namespace service::storage {
/** Validate complete copied control records before dispatch or retaining FDs.
 * Zero unused fields keep operations unambiguous; request identity/password
 * never substitute for the kernel-stamped peer or delegated user-srv proof. */
inline bool valid(const tunix_storage_service_request& r, uint64_t next, unsigned descriptors) {
    if (r.version != TUNIX_STORAGE_SERVICE_VERSION || r.size != sizeof(r) || !next ||
        r.sequence != next || r.operation > TU_STORAGE_BROKER_STATUS)
        return false;
    size_t at = 0;
    while (at < sizeof(r.password) && r.password[at])
        ++at;
    if (at == sizeof(r.password))
        return false;
    while (at < sizeof(r.password))
        if (r.password[at++])
            return false;
    if (r.operation == TU_STORAGE_BROKER_OPEN) {
        if (r.kind == TU_STORAGE_BROKER_UUID_DATA) {
            if (descriptors || r.device || r.first || r.sectors ||
                (r.partition != 4 && r.partition != 16) || !r.access ||
                (r.access & ~(TU_STORAGE_READ | TU_STORAGE_WRITE)))
                return false;
            const auto* id = reinterpret_cast<const unsigned char*>(r.slots);
            for (unsigned i = r.partition; i < sizeof(r.slots); ++i)
                if (id[i])
                    return false;
            return true;
        }
        if (descriptors || !r.device || r.partition > TUNIX_STORAGE_PARTITIONS ||
            r.kind < TU_STORAGE_BROKER_DATA || r.kind > TU_STORAGE_BROKER_LAYOUT_READ)
            return false;
        if (r.kind == TU_STORAGE_BROKER_DATA)
            return r.access && !(r.access & ~(TU_STORAGE_READ | TU_STORAGE_WRITE)) && !r.slots[0] &&
                   !r.slots[1];
        if (r.access)
            return false;
        return r.kind == TU_STORAGE_BROKER_EDIT
                   ? !r.partition
                   : (!r.slots[0] && !r.slots[1] &&
                      (r.kind != TU_STORAGE_BROKER_LAYOUT_READ || !r.partition));
    }
    if (r.kind || r.partition || r.access || r.first || r.sectors || r.slots[0] || r.slots[1] ||
        r.password[0])
        return false;
    return r.operation == TU_STORAGE_BROKER_BOOTSTRAP ? descriptors == 1 && r.device
                                                      : !descriptors && !r.device;
}
}
