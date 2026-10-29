#pragma once
#include <kernel/vfs.hpp>
#include <kernel/user_memory.hpp>

namespace kernel::user {
struct Process;
}

namespace kernel::terminal::direct {
// All sleepable connection edits run under the terminal authority gate.
// Enrollment order: process image -> Files enrollment -> terminal authority ->
// VM topology. Descriptor mutations take the latter three; foreground changes
// need only authority. Never acquire the Files gate from an authority callback.
// The broker may take the short direct index lock to close control words, but
// no broker request, user copy, VM operation or wait holds that index lock.
long enroll(user::Process&, unsigned descriptor, uintptr_t output);
long control(unsigned operation, uintptr_t buffer);
void withdraw_all();                   // Gate already exclusive.
void withdraw_process(user::Process&); // Gate already exclusive.
void withdraw_description(vfs::File&); // Gate already exclusive.
void retire_process(user::Process&);
void retire_files(vfs::Files&, int descriptor = -1);
void disconnected(); // Broker lock -> short direct index lock; no waits.
void wake();

// Serializes enrollment against descriptor mutation/sharing, not ordinary I/O.
// No short descriptor-table lock is held during withdrawal or backend calls.
class FilesChange {
    vfs::Files& files_;
    bool held_ = true;

public:
    explicit FilesChange(vfs::Files&, int descriptor = -1);
    ~FilesChange();
    void release();
    FilesChange(const FilesChange&) = delete;
    FilesChange& operator=(const FilesChange&) = delete;
};
}
