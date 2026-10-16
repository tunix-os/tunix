#pragma once
#include <kernel/spinlock.hpp>
#include <kernel/wait.hpp>
#include <tunix/abi.h>

namespace kernel::vfs {
struct Node;
struct Dentry;

// Namespace operations may block and return backend errors. Future service
// adapters can provide these operations without changing pathname semantics.
struct Filesystem {
    const char* name;
    long (*lookup)(Dentry&, const char*, Dentry*&);
    long (*entry)(Dentry&, int64_t, Dentry*&, const char*&);
};
struct File;

// Backends see kernel staging buffers and a checked transfer adapter, never a
// raw user address. Future RPC backends can replace operations behind a file.
struct Transfer {
    void* context;
    bool (*out)(void*, size_t, const void*, size_t);
    bool (*in)(void*, size_t, void*, size_t);
};

struct Operations {
    long (*read)(File&, Transfer&, size_t);
    long (*write)(File&, Transfer&, size_t);
    long (*ioctl)(File&, uint64_t, Transfer&, uint64_t);
    void (*release)(File&);
};

struct File {
    unsigned references = 1;
    Node* node = nullptr;
    Dentry* entry = nullptr;
    const Operations* operations = nullptr;
    thread::Mutex position_lock;
    int64_t position = 0;
    uint32_t flags = 0;
};

constexpr unsigned initial_descriptors = 32;
constexpr unsigned max_descriptors = 256;

struct Descriptor {
    File* file = nullptr;
    uint64_t rights = 0;
    bool close_on_exec = false;
};

struct Files {
    unsigned references = 1;
    SpinLock lock; // Lookup/publication only; never held across backend calls.
    Descriptor initial[initial_descriptors]{};
    Descriptor* entries = initial;
    unsigned capacity = initial_descriptors; // Grows under lock, never shrinks.
};

// The bootstrap namespace is immutable: nodes/mounts have permanent lifetime.
// Mutable filesystems must introduce owning path references before reclamation.
bool initialize();
Dentry* root();
long resolve(Dentry* base, const char* path, Dentry*& result);
long path(Dentry& node, char* output, size_t capacity);
bool directory(const Node& node);
bool directory(const Dentry& entry);
long image(Dentry* base, const char* path, const uint8_t*& data, size_t& bytes);
void stat(const Node& node, tunix_stat& output);
void stat(const Dentry& entry, tunix_stat& output);

Files* create_files();
Files* copy_files(Files& source);
void retain(Files& files);
void release(Files* files);
bool attach_console(Files& files);
void close_exec(Files& files);
// Check authority and pin in the same table transaction. A successful pin
// admits the operation even if the slot is subsequently closed or restricted.
long get(Files& files, int descriptor, uint64_t required, File*& result);
long rights_get(Files& files, int descriptor, uint64_t& result);
long rights_limit(Files& files, int descriptor, uint64_t rights);
void put(File* file);
long open(Files& files, Dentry* base, const char* path, unsigned flags);
long close(Files& files, int descriptor);
long duplicate(Files& files, int fd, int minimum, int target, bool cloexec);
long fcntl(Files& files, int fd, int command, uint64_t value);
long read(File& file, Transfer& transfer, size_t bytes);
long write(File& file, Transfer& transfer, size_t bytes);
long ioctl(File& file, uint64_t command, Transfer& transfer, uint64_t value);
long seek(File& file, int64_t offset, int origin);
long entries(File& file, Transfer& transfer, size_t bytes);

// A short process-context mutex acquisition may yield, but must observe pending
// signals/termination. Stream operations never retain this guard while waiting.
bool lock(thread::Mutex& mutex);
}
