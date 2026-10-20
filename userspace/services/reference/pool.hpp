#pragma once

#include "protocol.hpp"
#include <tunix.h>

namespace service_reference {

#if TUNIX_SELF_TESTS
// Quiescent caller only; fail the Nth setup resource operation on this thread.
// Zero disables injection. Production builds contain no injection state/branches.
void pool_test_fail_after(unsigned operation);
#endif

// Two fixed objects, page-aligned slot stride. No shared mutable control metadata.
// The owner must quiesce all local accesses before reset/destruction. Remote
// handles/mappings remain real owners and are never revoked by local teardown.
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
    int fd_[2]{-1, -1};
    uint8_t* view_[2]{};
    size_t size_{};
    uint32_t slots_{}, stride_{};
    bool server_{};
};

// Nonblocking, atomic OFFER with exactly two SCM_RIGHTS handles. Receive validates
// mode/identity/geometry before mapping and closes all installed handles on failure.
ssize_t send_pool_offer(int endpoint, const Setup& offer, const SharedPool& pool);
int receive_pool_offer(int endpoint, const Setup& requested, Setup& offer, SharedPool& pool);

}
