#pragma once

namespace kernel::power {
// Boot/mount-owned participants. Registration precedes publication, removal
// precedes destruction. prepare retains sleepable I/O exclusion on success;
// release pairs it on an aborted transition. No callback runs under a spinlock.
struct Storage {
    void* context = nullptr;
    long (*prepare)(void*) = nullptr;
    void (*release)(void*) = nullptr;
    long (*commit)(void*) = nullptr; // Mark clean while still frozen; irreversible.
};
/** Boot-long controller shutdown after every filesystem commit. No rollback. */
struct Controller {
    void* context = nullptr;
    bool (*shutdown)(void*) = nullptr;
};
bool add_controller(Controller&);
bool add(Storage&);
void remove(Storage&, void (*retire)(void*) = nullptr);
long request(unsigned operation);
}
