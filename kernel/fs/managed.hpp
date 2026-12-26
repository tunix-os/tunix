// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/vfs_namespace.hpp>
#include <kernel/debug.hpp>
#include <kernel/object_index.hpp>

namespace kernel::vfs {
/// In-memory name and cookie indexes. Writers own the directory mutex
/// or exclusive ancestry. Readers hold the mutex for a coherent snapshot.
struct Directory {
    thread::Mutex lock;
    ObjectIndex names, cookies;
    uint64_t revision = 1, next_cookie = 2;
};

namespace managed {
struct Lock {
    thread::Mutex* mutex;

    explicit Lock(thread::Mutex* value) : mutex(value) {
        if (mutex && !mutex->lock())
            debug::panic("namespace", "invalid mutation context");
    }

    ~Lock() {
        if (mutex)
            mutex->unlock();
    }
};

struct Entry {
    Dentry entry{};
    ObjectNode name_index, cookie_index;
    char name[TU_NAME_MAX + 1]{};
};

void prepare(Entry&, const char* name, Dentry* parent, Node&);
bool room(const Directory&);
Dentry* find(Directory&, const char* name);
void insert(Directory&, Dentry&);
void remove(Directory&, Dentry&);
void links(Node&, int delta, bool clear = false);
long lookup(Dentry&, const char*, Path&);
long enumerate(File&, int64_t cookie, tunix_dirent&);

/// Both directories are pinned under the topology writer. Only the
/// legacy trusted entry point publishes its own move notification.
long rename_locked(const Path&, const char*, const Path&, const char*, bool announce);
}
}
