// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/workload_resources.hpp>
#include <kernel/vfs.hpp>
#include <kernel/heap.hpp>
#include <kernel/object_index.hpp>
#include <kernel/user_memory.hpp>
#include <tunix/service_io.h>

namespace kernel::user {
struct Process;
}

namespace kernel::service_binding {
/// Backend-gate protected list of status mirrors for one open file description.
struct FlagMirror {
    uint32_t* flags = nullptr;
    FlagMirror* next = nullptr;
    FlagMirror** previous = nullptr;
};

/**
 * Policies own their authority gate and service protocol. The pool owns CPU
 * mappings and file/space pins. Lifecycle callbacks run outside the index lock;
 * notification_key only snapshots immutable identity while its file pin is held.
 */
struct Backend {
    uint32_t interface; ///< Protocol selector, never an authority token.
    void (*lock)();
    void (*unlock)();
    bool (*matches)(const vfs::File&);
    bool (*eligible)(user::Process&, vfs::File&); ///< Recheck policy on the actual description.
    /// Return a retained provider space and its exact service incarnation.
    user::Space* (*pin_owner)(vfs::File&, uint64_t& incarnation);
    /// The pinned immutable description supplies backend identity, never a caller-selected FD.
    long (*attach)(vfs::File&, uint64_t identity, uint64_t incarnation,
                   const uintptr_t (&addresses)[3]);
    /// True proves peer pointers were dropped. False retains inert server VAs
    /// so a delayed worker can never access a replacement binding at that address.
    bool (*detach)(vfs::File&, uint64_t identity, uint64_t incarnation);
    bool (*activate)(uint64_t incarnation, uint32_t* open);
    void (*kick)(); ///< Prompt inspection; notification is not request completion.
    uint32_t (*metadata)(const vfs::File&) =
        nullptr; ///< Immutable backend-specific control metadata.
    /// Optional multiplexing policy, derived from this file's admitted provider.
    /// Returns the startup lane count and selects this immutable socket's owner.
    unsigned (*group_lane)(const vfs::File&, unsigned& lane) = nullptr;
    /// Optional nonblocking final policy check against the pinned file. Replaces
    /// activate, and must serialize control->open with asynchronous close hooks.
    bool (*activate_file)(vfs::File&, uint64_t incarnation, uint32_t* open) = nullptr;
    /// Optional bounded immutable snapshot under index lock; no waits or authority lookups.
    uint64_t (*notification_key)(const vfs::File&) = nullptr;
    void (*kick_key)(uint64_t) =
        nullptr; ///< Notification after index unlock; no file pointer escapes.
    void (*kick_lane)(uint64_t incarnation, unsigned lane) = nullptr;
    /// Only for protocols whose direct offers are always nonblocking. A no-effect
    /// rejection rechecks current file flags on the mediated path.
    FlagMirror*& (*flag_mirrors)(vfs::File&) = nullptr;
    long (*attach_window)(vfs::File&, uint64_t identity, uintptr_t cursor, uintptr_t data,
                          unsigned pages, bool transmit) = nullptr;
};

using Export = long (*)(user::Process&, uintptr_t output, uint32_t interface, unsigned descriptor,
                        uint64_t identity, uintptr_t control);

/** Demand-allocated process-bound mapping ledger; backend gates serialize lifecycle changes.
 *
 * Kernel-side lifetime owner for direct service mappings and file/space pins.
 * Enroll only after the backend authorizes the actual file description. Release
 * closes this process-bound mapping identity without closing the application FD.
 * @see [Subsystem contract](service-dispatch.md)
 */
class Pool {
    // Append-only control records in one mapping cohort. A full cohort
    // continues serving its members while a new cohort admits later sockets.
    static constexpr unsigned group_members = 512;
    static constexpr unsigned control_stride = 64,
                              control_pages = group_members * control_stride / 4096;

    struct GroupLane {
        ObjectNode index;
        uint64_t physical = 0;
        uintptr_t client_address[2]{}, server_address[2]{};
    };

    struct Group {
        ObjectNode admitting;
        user::Space *client = nullptr, *server = nullptr; // Members retain these pins.
        uint64_t physical = 0;
        unsigned lanes = 0, members = 0, issued = 0;
        uintptr_t client_control = 0, server_control = 0;
        ObjectIndex used_lanes;
        bool exposed = false, uncertain = false, accepts = false;
    };

    struct Binding {
        ObjectNode identity_node, descriptor_node, provider_node;
        uint64_t identity = 0, incarnation = 0, physical = 0;
        Group* group = nullptr;
        uint32_t* completion = nullptr;
        user::Process* process = nullptr;
        user::Space *client = nullptr, *server = nullptr;
        vfs::Files* files = nullptr;
        vfs::File* file = nullptr;
        int descriptor = -1;
        unsigned lane = 0;
        FlagMirror mirror;

        struct Window {
            user::workload::Controller* payer = nullptr;
            uint64_t physical{};
            uintptr_t client[2]{}, server[2]{};
            unsigned pages{};
            bool exposed{};
        } rx, tx;

        uintptr_t client_address[3]{}, server_address[3]{};
        tunix_service_control_page* control = nullptr;
        bool attached = false, exposed = false, charged = false;
    };

    ObjectIndex identities_, descriptors_, by_provider_, admitting_groups_;

    using Key = unsigned __int128;

    static Key key(uint64_t owner, uint64_t member = 0) {
        return (Key{owner} << 64) | member;
    }

    static Binding* binding(const ObjectNode* node) {
        return node ? static_cast<Binding*>(node->object) : nullptr;
    }

    static ObjectNode* first_for(const ObjectIndex& index, uint64_t owner) {
        auto* node = index.lower_bound(key(owner));
        return node && uint64_t(node->key >> 64) == owner ? node : nullptr;
    }

    const Backend& backend_;
    SpinLock index_lock_;
    thread::WaitQueue completions_;
    uint64_t next_identity_ = 2;
#if TUNIX_SELF_TESTS
    bool test_no_backing_ = false; ///< Bootstrap-only physical allocation refusal.
#endif

    struct Wait {
        Pool* pool;
        user::Process* process;
        uint64_t identity;
        uint32_t sequence;
    };

    Binding* find(const Wait&);
    static bool complete(void*);
    static uint32_t* sequence(const Binding&);
    void drop(Binding&);
    void drop_window(Binding&, Binding::Window&, bool detached, bool transmit);
    bool prepare_group(Binding&, unsigned lanes, unsigned lane);
    static bool map_group_region(Group&, uint64_t physical, unsigned pages, unsigned writer,
                                 uintptr_t& client, uintptr_t& server);
    static void retire_group_region(Group&, uintptr_t client, uintptr_t server, bool exposed);
    static GroupLane* prepare_group_lane(Group&, unsigned);
    void drop_group(Binding&, bool detached);
    void stop_group_admission(Group&);
    void destroy_group(Group&);

public:
    constexpr explicit Pool(const Backend& backend) : backend_(backend) {}
#if TUNIX_SELF_TESTS
    static void self_test();
#endif

    uint32_t interface() const {
        return backend_.interface;
    }

    void lock() {
        backend_.lock();
    }

    void unlock() {
        backend_.unlock();
    }

    bool matches(vfs::File& file) const {
        return backend_.matches(file);
    }

    /** Prepare mappings and export a protected control address.
     * The caller serializes process image changes. Failed publication retires
     * prepared resources; exposed addresses retain inert backing.
     */
    long enroll(user::Process&, unsigned descriptor, uintptr_t output, Export);
    /** Retire this process's exact binding without closing its descriptor.
     * @return Zero on retirement, or negative ENOENT for a stale/foreign identity.
     */
    long release(user::Process&, uint64_t identity);
    long window(user::Process&, uint64_t identity, unsigned demand, bool transmit);
    /// Kick the provider, optionally waiting for the requested response sequence.
    long wait(user::Process&, uint64_t identity, uint32_t sequence, bool kick_only);
    /// Callers already hold this backend's authority gate for withdrawals.
    void withdraw_all();
    /// Nonblocking closure for last-FD hooks; does not require the backend gate.
    /// Predicate borrows an immutable file under the index lock and must not wait.
    /// Sleepable withdrawal follows separately under the backend gate.
    void invalidate_matching(bool (*)(const vfs::File&, const void*), const void*);
    /// Caller holds the backend gate; predicate borrows an immutable pinned file.
    void withdraw_matching(bool (*)(const vfs::File&, const void*), const void*);
    void withdraw_process(user::Process&);
    void withdraw_description(vfs::File&);

    FlagMirror** flag_mirrors(vfs::File& file) {
        return backend_.flag_mirrors ? &backend_.flag_mirrors(file) : nullptr;
    }

    void retire_process(user::Process&);
    void retire_files(vfs::Files&, int descriptor);
    /// Close matching controls; zero selects all. Broker lock -> short pool index lock, no waits.
    void disconnected(uint64_t incarnation = 0);
    void wake();
};

/**
 * One common process/descriptor lifecycle entry point. Backends remain explicit
 * and compiled; no userspace-provided kernel callbacks or new authority registry.
 */
void retire_process(user::Process&);
long control(unsigned operation, uintptr_t request);
/// Scalar WAIT/KICK for a negotiated protocol with no extra request fields.
long notify(unsigned operation, uint64_t protocol, uint64_t identity);

/** Serialize descriptor mutation with enrollment and withdraw affected bindings. */
class FilesChange {
    vfs::Files& files_;
    bool held_ = true;

public:
    explicit FilesChange(vfs::Files&);
    /// Call after validating a real mutation, before publishing the changed slot.
    void retire(unsigned descriptor);
    /// Whole-table transitions such as exec or sharing a table across processes.
    void retire_all();
    ~FilesChange();
    void release();
    FilesChange(const FilesChange&) = delete;
    FilesChange& operator=(const FilesChange&) = delete;
};

/**
 * Hold the owning backend gate through F_SETFL publication, preventing another
 * FD table sharing this description from reenrolling with stale flags.
 */
class DescriptionChange {
    vfs::File* local_ = nullptr;
    Pool* pool_ = nullptr;
    FlagMirror** mirrors_ = nullptr;

public:
    explicit DescriptionChange(vfs::File&);
    ~DescriptionChange();
    void published(unsigned flags);
    DescriptionChange(const DescriptionChange&) = delete;
    DescriptionChange& operator=(const DescriptionChange&) = delete;
};
}
