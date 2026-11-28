#pragma once
#include <kernel/vfs.hpp>

namespace kernel::servicefs {
/**
 * Trusted bridge API. A later authenticated service transport must own a pin
 * throughout each call; a manifest or request identity is not itself authority.
 */
struct Entry {
    unsigned parent; ///< Parent precedes child; entry zero is the root directory.
    unsigned key;    ///< Zero is a directory; nonzero keys select provider content.
    char name[64];
};

struct Request {
    uint64_t id;
    unsigned key;
    security::Credentials credentials;
};
struct Instance;
/**
 * The creator must retire even an unpublished instance before dropping its pin.
 */
Instance* create(const Entry*, unsigned count, uint64_t device);
/**
 * Creator configures these once before publication. Wake never blocks; final
 * reclamation releases provider authority charges after the last retained path.
 */
void configure(Instance&, void* lifetime, void (*wake)(void*), void (*finalize)(void*));
bool attached(Instance&);
bool owns_root(Instance&, const vfs::Path&);
void retain(Instance&);
void release(Instance*);
long publish(Instance&, const vfs::Path& covered);
long publish(Instance&, vfs::MountNamespace&, const vfs::Path& covered);
void retire(Instance&); // Detach and close admission; completed snapshots survive.
/**
 * A fetched request remains owned until reply/cancellation. Failed transport
 * copyout must requeue that exact identity; IDs never retarget reused slots.
 */
long fetch(Instance&, Request&, uint64_t deadline);
bool requeue(Instance&, uint64_t id);
/// Copy directly into charged snapshot backing. A failed copy leaves the request pending.
long reply(Instance&, uint64_t id, vfs::Transfer&, size_t size, long error = 0);
long reply(Instance&, uint64_t id, const void* bytes, size_t size, long error = 0);
unsigned retained_instances();
void self_test();
}
