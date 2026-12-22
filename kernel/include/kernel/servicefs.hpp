// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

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
 * Creator configures these once before publication. Callbacks never block.
 * Publication reports whether scoped attachments remain. Finalization runs
 * after the last retained path and releases the callback context.
 */
void configure(Instance&, void* lifetime, void (*wake)(void*), void (*publication)(void*, bool),
               void (*finalize)(void*));
bool owns_root(const vfs::Path&, void (*publication)(void*, bool));
bool has_pending(const Instance&);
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
