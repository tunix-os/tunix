// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once

#include "protocol.hpp"
#include <tunix.h>

namespace service_reference {

#if TUNIX_SELF_TESTS
// Quiescent caller only; fail the Nth setup resource operation on this thread.
// Zero disables injection. Production builds contain no injection state/branches.
void pool_test_fail_after(unsigned operation);
#endif

/**
 * Owns two fixed payload objects with page-aligned slot stride and no shared
 * mutable control metadata. Create on the offering side or adopt the exact
 * transferred descriptors on the receiving side. Pointer accessors borrow local
 * mappings until reset/destruction; quiesce all local accesses before either.
 * Remote handles/mappings remain owners and are not revoked by local teardown.
 * @see [Shared payload contract](service-execution.md)
 */
class SharedPool {
public:
    SharedPool() = default;
    ~SharedPool();
    SharedPool(const SharedPool&) = delete;
    SharedPool& operator=(const SharedPool&) = delete;
    int create(uint32_t slots, uint32_t payload_bytes);
    // Takes both descriptors on every path. Requires exact attenuated rights.
    int adopt(int input, int output, uint32_t slots, uint32_t payload_bytes);
    void reset();

    size_t size() const {
        return size_;
    }

    const uint8_t* input(unsigned slot) const;
    const uint8_t* output(unsigned slot) const;
    uint8_t* writable_input(unsigned slot);
    uint8_t* writable_output(unsigned slot);

    // Borrowed, already attenuated descriptors for OFFER only.
    int descriptor(unsigned index) const {
        return index < 2 ? fd_[index] : -1;
    }

private:
    int map(uint32_t slots, uint32_t payload_bytes, bool server);
    int fd_[2]{-1, -1};  ///< Owned input/output shared-object descriptors.
    uint8_t* view_[2]{}; ///< Local mappings with side-specific write permissions.
    size_t size_{};      ///< Byte extent of each mapped payload object.
    uint32_t slots_{}, stride_{};
    bool server_{}; ///< Selects which side may write each payload object.
};

// Nonblocking, atomic OFFER with exactly two SCM_RIGHTS handles. Receive validates
// mode/identity/geometry before mapping and closes all installed handles on failure.
ssize_t send_pool_offer(int endpoint, const Setup& offer, const SharedPool& pool);
int receive_pool_offer(int endpoint, const Setup& requested, Setup& offer, SharedPool& pool);

}
