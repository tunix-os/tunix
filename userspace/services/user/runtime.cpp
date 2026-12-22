// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "runtime.hpp"
#include <tunix/group_edit.h>
#include "../control_packet.hpp"
#include "../control_runtime.hpp"
#include "rate_windows.hpp"
#include "account_exec.hpp"
#include "sudo_cache.hpp"
#include "settings.hpp"
#include "time_settings.hpp"
#include <sys/stat.h>
#include "config.hpp"
#include "sessions.hpp"
#include <tunix/network_service.h>
#include <tunix/seat.h>
#include <tunix/display_inventory.h>
#include <tunix/storage.h>
#include <tunix/cap_profile.h>
#include <sys/ioctl.h>
#include "../shared_event.hpp"
#include <tunix/ipc.h>
#include <pthread.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
#include <new>

namespace service::users {
namespace {
constexpr unsigned accept_batch = 4;
enum class Phase : uint32_t { reading, queued, executing, complete, replying };

struct Conversation {
    int fd = -1;
    int reply_groups = -1;  ///< Sealed group backing for the current response.
    int attachment_fd = -1; ///< Storage requester proof or supplementary group list.
    Phase phase = Phase::reading;
    Conversation* next_client = nullptr;
    Conversation** job_link = nullptr;
    Conversation* next_job = nullptr;
    tunix_login_peer peer{};
    tunix_service_peer service_peer{};
    Context context{};
    uint64_t next = 1, deadline = 0, reply_after = 0;
    RecentAuthentication recent{};
    // Only the very next packet on this connection may answer a prompt.
    uint64_t challenge_sequence = 0, challenge_serial = 0, challenge_revision = 0;
    uint32_t change_uid = UINT32_MAX;
    uint64_t change_revision = 0, change_until = 0;
    Decision pending{};
    uint64_t pending_until = 0;
    tunix_user_request request{};
    tunix_user_reply reply{};
    Settings* settings = nullptr; ///< Allocated only for a desktop control connection.
};

uint64_t now() {
    timespec value{};
    if (clock_gettime(CLOCK_MONOTONIC, &value))
        return 0;
    return uint64_t(value.tv_sec) * 1000000000 + value.tv_nsec;
}

int64_t utc_day() {
    timespec value{};
    return clock_gettime(CLOCK_REALTIME, &value) || value.tv_sec < 0 ? -1 : value.tv_sec / 86400;
}

// Publication owns one reference. Workers hash against immutable revisions;
// only an editor allocates a private candidate. The last reader wipes hashes.
struct Version {
    unsigned references = 1;
    Database data;

    static Version* create(const Database* base = nullptr) {
        void* memory = malloc(sizeof(Version));
        if (!memory)
            return nullptr;
        auto* version = new (memory) Version{};
        if (base && !version->data.clone_from(*base)) {
            version->release();
            return nullptr;
        }
        return version;
    }

    void retain() {
        __atomic_add_fetch(&references, 1u, __ATOMIC_RELAXED);
    }

    void release() {
        if (__atomic_sub_fetch(&references, 1u, __ATOMIC_ACQ_REL))
            return;
        this->~Version();
        free(this);
    }
};

struct VersionPin {
    Version* version;

    ~VersionPin() {
        if (version)
            version->release();
    }
};

struct Lock {
    pthread_mutex_t& mutex;

    explicit Lock(pthread_mutex_t& m) : mutex(m) {
        pthread_mutex_lock(&mutex);
    }

    ~Lock() {
        pthread_mutex_unlock(&mutex);
    }
};

struct Runtime {
    Config config;
    Store store;
    Version* current = nullptr;
    int needs_setup = 0;
    // Serialize edits and final authorization checks. Ordinary status and
    // roster queries can observe the prior revision throughout store I/O.
    pthread_mutex_t publication = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_t time_settings = PTHREAD_MUTEX_INITIALIZER;
    Sessions sessions;
    uint64_t incarnation = 0;
    bool autologin = false;
    pthread_mutex_t account_lock = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_t queue_lock = PTHREAD_MUTEX_INITIALIZER;
    pthread_cond_t available = PTHREAD_COND_INITIALIZER;
    bool stopping = false, degraded = false;

    RateWindows rates;
    SudoCache sudo_cache; ///< publication gate, independent of account-edit conversations.
    Conversation* clients = nullptr;
    unsigned count = 0;
    control::Jobs<Conversation> jobs;
    tunix::service::EventState* completion = nullptr;
    uint64_t next_connection = 1;
    unsigned initialized = 0;
    int startup_error = 0;

    void lock() {
        pthread_mutex_lock(&account_lock);
    }

    void unlock() {
        pthread_mutex_unlock(&account_lock);
    }
};

void retire(Runtime& runtime, Conversation*& link) {
    auto* client = link;
    link = client->next_client;
    --runtime.count;
    if (client->fd >= 0)
        close(client->fd);
    if (client->attachment_fd >= 0)
        close(client->attachment_fd);
    if (client->reply_groups >= 0)
        close(client->reply_groups);
    explicit_bzero(&client->request, sizeof(client->request));
    if (client->settings) {
        explicit_bzero(client->settings, sizeof(Settings));
        client->settings->~Settings();
        free(client->settings);
    }
    client->~Conversation();
    free(client);
}

int seal_groups(const Records<uint32_t>& groups) {
    const auto used = groups.size() * sizeof(uint32_t);
    const auto bytes = (used + 4095) & ~size_t(4095);
    const int fd = tunix_shm_create(bytes, O_CLOEXEC);
    if (fd < 0)
        return -1;
    auto* mapped = mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (mapped != MAP_FAILED) {
        memcpy(mapped, groups.begin(), used);
        if (!munmap(mapped, bytes) &&
            !tunix_shm_add_seals(fd, TU_SHM_SEAL_WRITE | TU_SHM_SEAL_SEAL))
            return fd;
    }
    const int error = errno;
    close(fd);
    errno = error;
    return -1;
}

void describe(Conversation& client, const Decision& decision, bool metadata_only = false) {
    auto& reply = client.reply;
    reply.error = decision.error;
    reply.password_change_required = decision.password_change_required;
    reply.revision = decision.revision;
    if (decision.error)
        return;
    const auto count = decision.groups.size();
    if (count <= TUNIX_USER_GROUPS) {
        if (count)
            memcpy(reply.groups, decision.groups.begin(), count * sizeof(uint32_t));
        reply.group_count = count;
    } else if (client.request.flags & TU_USER_EXTENDED_GROUPS) {
        client.reply_groups = seal_groups(decision.groups);
        if (client.reply_groups < 0) {
            reply.error = errno;
            return;
        }
        reply.group_count = count;
    } else if (!metadata_only) {
        reply.error = E2BIG;
        return;
    }
    reply.uid = decision.uid;
    reply.gid = decision.gid;
    strcpy(reply.name, decision.name);
    strcpy(reply.home, decision.home);
    strcpy(reply.shell, decision.shell);
}

// Membership in "admin" has explicit policy meaning. An account named
// "admin" must not acquire that authority through its default private group.
const char* private_group(const char* name) {
    return !strcmp(name, "admin") ? "admin-login" : name;
}

// Resolve the entire list against the private candidate. An unknown name,
// failed allocation or invalid final credential set discards every change.
int edit_groups(Database& db, unsigned slot, const tunix_user_request& request, int fd) {
    const auto mode = request.flags & (TU_GROUPS_APPEND | TU_GROUPS_REMOVE);
    if (!(request.flags & TU_GROUPS_SET))
        return mode ? EINVAL : db.validate();
    const size_t length = request.purpose;
    if (mode && (!length || request.operation != TU_USER_MODIFY ||
                 mode == (TU_GROUPS_APPEND | TU_GROUPS_REMOVE)))
        return EINVAL;
    if (length > size_t(TU_NGROUPS_MAX) * sizeof(Group::name))
        return E2BIG;
    using Edit = Database::GroupEdit;
    const auto change = !mode                      ? Edit::replace
                        : mode == TU_GROUPS_APPEND ? Edit::append
                                                   : Edit::remove;
    if (!length)
        return db.supplementary(slot, nullptr, 0, change);

    const size_t bytes = (length + 4095) & ~size_t(4095);
    struct stat st{};
    if (tunix_shm_get_seals(fd) != (TU_SHM_SEAL_WRITE | TU_SHM_SEAL_SEAL) || fstat(fd, &st) ||
        st.st_size != off_t(bytes))
        return EINVAL;
    void* mapping = mmap(nullptr, bytes, PROT_READ, MAP_SHARED, fd, 0);
    if (mapping == MAP_FAILED)
        return errno;
    const int result = db.supplementary(slot, static_cast<const char*>(mapping), length, change);
    munmap(mapping, bytes);
    return result;
}

int mutation(Database& db, const tunix_user_request& request, int fd) {
    const int slot = db.user(request.name);
    const auto kind = request.flags & TU_USER_CREATE_SYSTEM ? IdClass::system : IdClass::login;
    switch (request.operation) {
    case TU_USER_ADD: {
        if (request.flags & ~(TU_USER_CREATE_HOME | TU_USER_CREATE_SYSTEM | TU_GROUPS_SET))
            return EINVAL;
        uint32_t gid = request.gid;
        if (gid == UINT32_MAX) {
            const int group = db.add_group(private_group(request.name), kind);
            if (group < 0)
                return -group;
            gid = db.groups[group].gid;
        }
        const int result = db.add_user(request.name, gid, request.home, request.shell, kind);
        if (result < 0)
            return -result;
        strcpy(db.accounts[result].description, request.description);
        return edit_groups(db, result, request, fd);
    }
    case TU_USER_MODIFY: {
        constexpr unsigned fields = TU_USER_EDIT_NAME | TU_USER_EDIT_HOME | TU_USER_EDIT_SHELL |
                                    TU_USER_EDIT_DESCRIPTION | TU_USER_EDIT_GROUP |
                                    TU_USER_EDIT_LOCK | TU_USER_EDIT_UNLOCK | TU_GROUPS_SET |
                                    TU_GROUPS_APPEND | TU_GROUPS_REMOVE;
        if (!request.flags || (request.flags & ~fields) ||
            ((request.flags & TU_USER_EDIT_LOCK) && (request.flags & TU_USER_EDIT_UNLOCK)))
            return EINVAL;
        if (slot < 0)
            return ENOENT;
        auto& account = db.accounts[slot];
        int error;
        if ((request.flags & TU_USER_EDIT_NAME) &&
            (error = db.rename_user(request.name, request.replacement)))
            return error;
        if (request.flags & TU_USER_EDIT_HOME)
            strcpy(account.home, request.home);
        if (request.flags & TU_USER_EDIT_SHELL)
            strcpy(account.shell, request.shell);
        if (request.flags & TU_USER_EDIT_DESCRIPTION)
            strcpy(account.description, request.description);
        if (request.flags & TU_USER_EDIT_GROUP) {
            if (db.group(request.gid) < 0)
                return ENOENT;
            account.gid = request.gid;
        }
        if ((request.flags & TU_USER_EDIT_LOCK) && account.hash[0] != '!') {
            const size_t length = strlen(account.hash);
            if (length + 1 >= sizeof(account.hash))
                return EOVERFLOW;
            memmove(account.hash + 1, account.hash, length + 1);
            account.hash[0] = '!';
        }
        if ((request.flags & TU_USER_EDIT_UNLOCK) && account.hash[0] == '!') {
            if (!Password::admitted(account.hash + 1))
                return EINVAL; // Unlock must never turn ! into an empty password.
            memmove(account.hash, account.hash + 1, strlen(account.hash));
        }
        return edit_groups(db, slot, request, fd);
    }
    case TU_USER_DELETE:
        return request.flags ? EINVAL : db.remove_user(request.name);
    case TU_GROUP_ADD: {
        if (request.flags & ~TU_USER_CREATE_SYSTEM)
            return EINVAL;
        const int result = db.add_group(request.name, kind);
        return result < 0 ? -result : 0;
    }
    case TU_GROUP_RENAME:
        return request.flags ? EINVAL : db.rename_group(request.name, request.replacement);
    case TU_GROUP_DELETE:
        return request.flags ? EINVAL : db.remove_group(request.name);
    case TU_GROUP_MEMBER:
        if (request.flags & ~TU_USER_EDIT_ADD_MEMBER)
            return EINVAL;
        return db.membership(request.name, request.replacement,
                             request.flags & TU_USER_EDIT_ADD_MEMBER);
    default:
        return ENOTSUP;
    }
}

bool administrator_ready(const Database& db) {
    for (unsigned i = 0; i < db.accounts.size(); ++i)
        if (db.accounts[i].used && db.accounts[i].uid >= tunix::accounts::login_min &&
            db.administrator(i) && Password::admitted(db.accounts[i].hash))
            return true;
    return false;
}

bool storage_requester(const Runtime& runtime, const Conversation& client,
                       tunix_login_peer& requester) {
    const auto& service = client.service_peer;
    if (service.role != TU_ROLE_STORAGE || service.flags != TUNIX_SERVICE_PEER_DELEGATED ||
        !service.incarnation || !service.image || service.provider != runtime.incarnation ||
        client.attachment_fd < 0)
        return false;
    tunix_storage_requester proof{};
    if (ioctl(client.attachment_fd, TUNIX_STORAGE_REQUESTER, &proof) ||
        proof.version != TUNIX_STORAGE_VERSION || proof.size != sizeof(proof) ||
        proof.provider != service.incarnation || proof.image != service.image)
        return false;
    requester = proof.requester;
    return requester.version == TUNIX_LOGIN_VERSION && requester.size == sizeof(requester) &&
           requester.process;
}

int authorize(Runtime& runtime, Conversation& client, const Database& db, Authenticator& auth,
              const tunix_account_review& peer) {
    const auto& request = client.request;
    const bool launch = peer.serial != 0;
    const bool sudo = !launch || peer.purpose == TU_USER_SUDO;
    const bool verify = request.flags == TU_USER_VERIFY;
    const auto* target = launch ? peer.name : "root";
    const auto& context = client.context;
    auto& reply = client.reply;
    uint64_t cached_until = 0;
    if (request.flags && !verify &&
        (launch || (request.flags != TU_USER_FORGET && request.flags != TU_USER_FORGET_ALL &&
                    request.flags != TU_USER_LIST)))
        return EINVAL;
    // The kernel supplies the entire launch description. Reject conflicting
    // account edits, session records or a second target in the RPC envelope.
    constexpr tunix_user_session empty{};
    if (request.purpose || request.gid || request.name[0] || request.replacement[0] ||
        request.description[0] || request.home[0] || request.shell[0] || request.new_password[0] ||
        (!verify && request.password[0]) || memcmp(&request.session_record, &empty, sizeof(empty)))
        return EINVAL;
    if (verify &&
        (client.challenge_sequence != request.sequence || client.challenge_serial != peer.serial ||
         client.challenge_revision != db.revision))
        return ESTALE;
    if (sudo) {
        Lock gate(runtime.publication);
        if (&runtime.current->data != &db || runtime.degraded)
            return ESTALE;
        if (request.flags == TU_USER_FORGET || request.flags == TU_USER_FORGET_ALL) {
            runtime.sudo_cache.forget(peer, request.flags == TU_USER_FORGET_ALL);
            return 0;
        }
        const int slot = db.user(context.uid);
        if (slot < 0 || !db.administrator(unsigned(slot)))
            return EPERM;
        if (request.flags == TU_USER_LIST)
            return 0;
        if (!verify)
            cached_until = runtime.sudo_cache.current(peer, db.revision, now());
    }
    if (!verify && !cached_until && context.uid) {
        client.challenge_sequence = request.sequence + 1;
        client.challenge_serial = peer.serial;
        client.challenge_revision = db.revision;
        reply.flags = TU_USER_NEED_PASSWORD;
        return 0;
    }

    // Neither an already authenticated caller nor root needs a password
    // check for an unknown destination. Only rate-limited VERIFY may hash.
    if (!verify && db.user(target) < 0)
        return EACCES;

    // Never lend this timestamp to the public account-edit conversation.
    // A cache hit skips only the password hash, including for sudo -u.
    const auto started = now();
    if (cached_until && (!started || started >= cached_until))
        return ESTALE;
    RecentAuthentication recent{context, db.revision, cached_until, context.uid};
    auto decision =
        auth.authenticate(db, context, sudo ? Purpose::elevate : Purpose::switch_user, target,
                          request.password, started, utc_day(), cached_until ? &recent : nullptr);
    reply.password_change_required = decision.password_change_required;
    if (decision.error)
        return decision.error;
    if (peer.flags & TU_ACCOUNT_SHELL) {
        const auto* base = strrchr(decision.shell, '/');
        if (!base || !base[1] || !strcmp(base, "/nologin") || !strcmp(base, "/false"))
            return EACCES;
    }

    Lock gate(runtime.publication);
    const auto time = now();
    if (&runtime.current->data != &db || runtime.degraded || !time ||
        (cached_until && !runtime.sudo_cache.current(peer, db.revision, time)))
        return ESTALE;
    if (launch) {
        if (const auto error = approve_account_exec(peer, decision))
            return error;
    } else {
        tunix_account_review live{};
        if (review_account_exec(client.peer, client.service_peer, 0, live) ||
            live.session != peer.session)
            return ESTALE;
    }
    reply.uid = decision.uid;
    if (sudo)
        runtime.sudo_cache.remember(peer, db.revision, time, runtime.config.sudo_timeout);
    return 0;
}

int review_desktop(Conversation& client, uint64_t provider) {
    const auto& login = client.peer;
    const auto& service = client.service_peer;
    if (service.flags || service.role || service.provider != provider || !service.image ||
        service.incarnation != login.process || !login.login.identity ||
        login.uid != login.real_uid || login.uid != login.login.uid)
        return EPERM;
    tunix_desktop_review peer{login.process,         service.image, login.login.identity,
                              client.settings->seat, login.pid,     login.uid};
    const auto rc =
        tunix_syscall6(TU_LOGIN_CONTROL, TU_LOGIN_DESKTOP_REVIEW, uintptr_t(&peer), 0, 0, 0, 0);
    if (rc < 0)
        return int(-rc);
    client.settings->seat = peer.seat;
    return 0;
}

// Both graphical and terminal edits arrive here with publication held,
// after the last caller and revision check. Home staging and recovery must
// follow exactly the same canonical commit on either path.
void publish_accounts(Runtime& runtime, VersionPin& pin, VersionPin& candidate, bool setup,
                      bool create_home, int created, tunix_user_reply& reply) {
    auto& snapshot = candidate.version->data;
    const auto& published = pin.version->data;
    // Serialize account edits with final admission. Revoke in-flight
    // decisions before disk IO, even if the store subsequently fails.
    const auto revoke = tunix_syscall6(TU_LOGIN_CONTROL, TU_LOGIN_REVOKE, 0, 0, 0, 0, 0);
    if (revoke < 0) {
        reply.error = int(-revoke);
        return;
    }
    runtime.sudo_cache.clear();
    int error = 0;
    const bool home = setup || create_home;
    if (home) {
        if (setup && runtime.store.needs_setup() != 1)
            error = EPERM;
        else
            error = runtime.store.prepare_home(snapshot.accounts[created]);
    }
    auto commit = Store::Commit::unchanged;
    if (!error)
        commit = runtime.store.commit(snapshot, error);
    bool damaged = commit == Store::Commit::repair_required;
    if (home && (!error || commit == Store::Commit::unchanged)) {
        int recovery =
            runtime.store.recover_home(commit == Store::Commit::unchanged ? published : snapshot);
        if (!recovery && !error && setup)
            recovery = runtime.store.finish_setup();
        if (recovery) {
            damaged = true;
            if (!error)
                error = recovery;
        }
    }

    runtime.lock();
    if (commit != Store::Commit::unchanged) {
        runtime.current = candidate.version;
        candidate.version = nullptr; // Transfer the editor's reference.
        pin.version->release();      // The worker's read pin still owns the old revision.
        if (!error && setup)
            runtime.needs_setup = 0;
    }
    runtime.degraded = damaged;
    reply.error = error;
    reply.flags = damaged ? TU_USER_DEGRADED : 0;
    reply.revision = runtime.current->data.revision;
    runtime.unlock();
}

int desktop_account(Runtime& runtime, Conversation& client, VersionPin& pin, const Context& context,
                    Password& password) {
    auto& panel = *client.settings;
    const auto& u = panel.request.user;
    const bool apply = panel.request.operation == TU_SETTINGS_APPLY;
    const bool create = apply && u.action == TU_ACCOUNT_CREATE;
    VersionPin candidate{nullptr};
    int slot = -1;
    if (apply) {
        auto& original = pin.version->data;
        if (panel.recent.revision != original.revision)
            return ESTALE;
        if (!Database::name_valid(u.name) || (create && (u.uid || !u.secret[0])))
            return EINVAL;
        if (!create && (u.uid < tunix::accounts::login_min || u.uid == context.uid))
            return EPERM;
        candidate.version = Version::create(&original);
        if (!candidate.version)
            return ENOMEM;
        auto& db = candidate.version->data;
        if (db.revision == UINT64_MAX)
            return EOVERFLOW;
        ++db.revision;
        slot = db.user(u.name);
        if (!create && (slot < 0 || db.accounts[slot].uid != u.uid))
            return ESTALE;
        if (u.action == TU_ACCOUNT_REMOVE) {
            if (int error = db.remove_user(u.name))
                return error;
        } else {
            if (create) {
                tunix_user_request add{};
                add.operation = TU_USER_ADD;
                add.gid = UINT32_MAX;
                strcpy(add.name, u.name);
                snprintf(add.home, sizeof(add.home), "/home/%s", u.name);
                strcpy(add.shell, access("/usr/bin/zsh", X_OK) ? "/bin/sh" : "/usr/bin/zsh");
                if (int error = mutation(db, add, -1))
                    return error;
                slot = db.user(u.name);
            } else if (u.action != TU_ACCOUNT_UPDATE)
                return EINVAL;
            auto& account = db.accounts[slot];
            strcpy(account.description, u.description);
            if (u.secret[0]) {
                const auto day = utc_day();
                if (day < 0)
                    return EIO;
                if (password.generate(u.secret, account.hash, runtime.config.password_cost))
                    return errno;
                account.aging[0] = day;
            }
            if (u.administrator && db.group("admin") < 0) {
                const int group = db.add_group("admin", IdClass::system);
                if (group < 0)
                    return -group;
            }
            if (bool(u.administrator) != db.administrator(slot)) {
                if (int error = db.membership(u.name, "admin", u.administrator))
                    return error;
                if (bool(u.administrator) != db.administrator(slot))
                    return EBUSY; // Primary admin membership requires an explicit primary GID change.
            }
        }
        if (int error = db.validate())
            return error;
    }
    Lock gate(runtime.publication);
    if (runtime.current != pin.version || runtime.degraded)
        return ESTALE;
    if (int error = review_desktop(client, runtime.incarnation))
        return error;
    if (int error = panel.admit(pin.version->data, context, now(), utc_day()))
        return error;
    if (!apply)
        return 0;
    tunix_user_reply result{};
    publish_accounts(runtime, pin, candidate, false, create, slot, result);
    if (result.flags & TU_USER_DEGRADED)
        panel.reply.status |= TU_SETTINGS_RELOAD;
    return result.error;
}

int settings_request(Runtime& runtime, Conversation& client, Authenticator& auth,
                     Password& password) {
    auto& settings = *client.settings;
    runtime.lock();
    VersionPin pin{runtime.current};
    pin.version->retain();
    const bool ready = !runtime.degraded && !runtime.needs_setup;
    runtime.unlock();
    if (!ready)
        return EIO;
    if (int error = review_desktop(client, runtime.incarnation))
        return error;
    // GUI applications need not retain a controlling tty. Bind their own
    // isolated conversation to the original physical login and seat activation.
    const Context context{client.peer.uid, client.context.connection,  client.peer.login.terminal,
                          settings.seat,   client.peer.login.identity, false};
    if (int error = settings.authenticate(pin.version->data, auth, context, now(), utc_day()))
        return error;

    if (settings.scope == TU_SETTINGS_USERS)
        return desktop_account(runtime, client, pin, context, password);

    // Never park the rest of the password worker pool behind runit. Only
    // this settings writer owns the filesystem names and supervisor commands.
    if (pthread_mutex_trylock(&runtime.time_settings))
        return EBUSY;

    struct Release {
        pthread_mutex_t& mutex;

        ~Release() {
            pthread_mutex_unlock(&mutex);
        }
    } release{runtime.time_settings};

    {
        Lock gate(runtime.publication);
        if (runtime.current != pin.version || runtime.degraded)
            return ESTALE;
        if (int error = review_desktop(client, runtime.incarnation))
            return error;
        if (int error = settings.admit(pin.version->data, context, now(), utc_day()))
            return error;
    }
    auto& reply = settings.reply;
    if (settings.request.operation == TU_SETTINGS_APPLY) {
        if (int error = apply_time_settings(settings.original, settings.request, reply.status))
            return error;
        reply.status |= TU_SETTINGS_RELOAD;
    }
    if (int error = read_time_settings(reply.time, reply.status))
        return error;
    reply.status &= ~TU_SETTINGS_RELOAD;
    settings.original = reply.time;
    return 0;
}

void execute(Runtime& runtime, Conversation& client, Authenticator& auth, Password& password) {
    auto& request = client.request;
    auto& reply = client.reply;
    reply = {};
    reply.version = TUNIX_USER_VERSION;
    reply.size = sizeof(reply);
    reply.sequence = request.sequence;
    // A remote rendezvous admits only the reviewed authentication methods. Console
    // autologin, setup, session registration and account mutation have separate
    // authority even when the daemon happens to run as uid zero.
    const bool display = client.service_peer.role == TU_ROLE_DISPLAY_POLICY;
    if (display != (request.operation == TU_USER_UNLOCK)) {
        reply.error = EPERM;
        return;
    }
    const bool remote = client.service_peer.flags & TUNIX_SERVICE_PEER_REMOTE_AUTH;
    const bool monitor = remote && (client.service_peer.flags & TUNIX_SERVICE_PEER_SESSION_MONITOR);
    const bool key =
        request.operation == TU_USER_SSH_KEY_CHECK || request.operation == TU_USER_SSH_KEY_VERIFIED;
    const bool session_login = request.operation == TU_USER_REMOTE_SESSION ||
                               request.operation == TU_USER_SSH_KEY_VERIFIED;
    if ((session_login || key) && !monitor) {
        reply.error = EPERM;
        return;
    }
    if (remote && (client.service_peer.provider != runtime.incarnation ||
                   client.service_peer.incarnation != client.peer.process ||
                   (!session_login && !key && request.operation != TU_USER_AUTHENTICATE) ||
                   request.purpose != TU_USER_LOGIN)) {
        reply.error = EPERM;
        return;
    }
    runtime.lock();
    reply.revision = runtime.current->data.revision;
    const bool degraded = runtime.degraded;
    const int needs_setup = runtime.needs_setup;
    if (request.operation == TU_USER_STATUS || request.operation == TU_USER_SESSION_NEXT) {
        if (request.flags || request.purpose)
            reply.error = EINVAL;
        else if (request.operation == TU_USER_STATUS)
            reply.flags = (degraded ? uint32_t(TU_USER_DEGRADED) : 0u) |
                          (needs_setup ? uint32_t(TU_USER_NEEDS_SETUP) : 0u);
        else if (runtime.sessions.next(request.session_record.identity, reply.session_record))
            reply.session = reply.session_record.identity;
        runtime.unlock();
        return;
    }
    VersionPin pin{runtime.current};
    pin.version->retain();
    runtime.unlock();
    const auto& published = pin.version->data;
    if (request.operation == TU_USER_EXEC || request.operation == TU_USER_SUDO_CACHE) {
        if (degraded || needs_setup || client.service_peer.provider != runtime.incarnation ||
            (request.operation == TU_USER_EXEC) != bool(request.revision)) {
            reply.error = degraded ? EIO : EPERM;
            return;
        }
        tunix_account_review peer{};
        reply.error = review_account_exec(client.peer, client.service_peer, request.revision, peer);
        if (!reply.error) {
            reply.error = authorize(runtime, client, published, auth, peer);
            if (reply.flags != TU_USER_NEED_PASSWORD)
                audit_account_exec(peer, request.flags, reply);
        }
        return;
    }
    if (display) {
        tunix_seat_guard seat{};
        const auto& peer = client.service_peer;
        if (degraded || request.flags || request.purpose ||
            peer.flags != TUNIX_SERVICE_PEER_DELEGATED || peer.provider != runtime.incarnation ||
            !peer.image || peer.incarnation != client.peer.process ||
            tunix_seat_guard_control(TU_GUARD_INSPECT, &seat) ||
            seat.supervisor != peer.incarnation || seat.serial != request.revision) {
            reply.error = EPERM;
            return;
        }

        // The supplied password is the only client-selected input. Resolve
        // the login itself from the kernel, check both account name and uid,
        // and never mint a login session or a cached privilege elevation.
        const auto check =
            auth.authenticate(published, client.context, Purpose::unlock, seat.login.name,
                              request.password, now(), utc_day(), nullptr);
        if (check.error || check.subject != seat.login.uid) {
            reply.error = EACCES;
            return;
        }
        Lock commit(runtime.publication);
        runtime.lock();
        const bool valid =
            !runtime.degraded && runtime.current->data.revision == published.revision;
        runtime.unlock();
        if (!valid || tunix_seat_guard_control(TU_GUARD_APPROVE, &seat))
            reply.error = ESTALE;
        else
            reply.session = seat.serial;
        return;
    }
    if (request.operation == TU_USER_STORAGE_AUTHORIZE) {
        tunix_login_peer principal{};
        if (degraded || request.flags || request.purpose ||
            !storage_requester(runtime, client, principal)) {
            reply.error = degraded ? EIO : EPERM;
            return;
        }
        const Context context{principal.uid,        client.context.connection, principal.terminal,
                              principal.generation, principal.login.identity,  false};
        RecentAuthentication recent{};
        if (principal.uid) {
            const auto decision = auth.authenticate(published, context, Purpose::elevate, "root",
                                                    request.password, now(), utc_day(), &recent);
            if (decision.error) {
                reply.error = decision.error;
                return;
            }
        }
        Lock commit(runtime.publication);
        runtime.lock();
        if (runtime.current->data.revision != published.revision || runtime.degraded)
            reply.error = ESTALE;
        else if (!Authenticator::administration_allowed(runtime.current->data, context, recent,
                                                        now(), utc_day()))
            reply.error = EPERM;
        else {
            reply = {};
            reply.version = TUNIX_USER_VERSION;
            reply.size = sizeof(reply);
            reply.sequence = request.sequence;
            reply.revision = runtime.current->data.revision;
            reply.uid = principal.uid;
            reply.gid = principal.gid;
            reply.session = principal.process;
            reply.terminal = principal.terminal;
            reply.generation = principal.generation;
        }
        runtime.unlock();
        return;
    }
    if (request.operation == TU_USER_SESSION_CLOSE ||
        request.operation == TU_USER_SESSION_RESTORE) {
        const auto& peer = client.service_peer;
        if (peer.role != TU_ROLE_INIT || peer.flags != TUNIX_SERVICE_PEER_SUPERVISOR ||
            peer.provider != runtime.incarnation || request.flags || request.purpose) {
            reply.error = EPERM;
            return;
        }
        runtime.lock();
        reply.error = request.operation == TU_USER_SESSION_CLOSE
                          ? runtime.sessions.close(request.session_record.identity)
                          : runtime.sessions.open(request.session_record, true);
        runtime.unlock();
        return;
    }
    if (request.operation == TU_USER_SESSION_OPEN) {
        const auto& record = request.session_record;
        if (client.context.uid != 0 || !client.context.privileged_login_worker ||
            record.identity != client.peer.process || record.pid != client.peer.pid ||
            record.terminal != client.context.terminal ||
            record.generation != client.context.generation || record.uid != client.pending.uid ||
            strcmp(record.name, client.pending.name) || !client.pending_until ||
            now() >= client.pending_until || (request.flags & ~TU_USER_EXTENDED_GROUPS) ||
            request.purpose) {
            reply.error = EPERM;
            return;
        }
        describe(client, client.pending);
        if (reply.error)
            return;
        Lock commit(runtime.publication);
        runtime.lock();
        if (runtime.degraded || request.revision != runtime.current->data.revision ||
            client.pending.revision != runtime.current->data.revision) {
            reply.error = ESTALE;
        } else {
            auto accepted = record;
            timespec wall{};
            accepted.started_ns = clock_gettime(CLOCK_REALTIME, &wall) || wall.tv_sec < 0
                                      ? 0
                                      : uint64_t(wall.tv_sec) * 1000000000 + wall.tv_nsec;
            const int error = runtime.sessions.open(accepted);
            if (!error) {
                reply.session_record = accepted;
                reply.session = accepted.identity;
                reply.terminal = accepted.terminal;
                reply.generation = accepted.generation;
            } else {
                reply.error = error;
            }
        }
        runtime.unlock();
        client.pending = {};
        client.pending_until = 0;
        return;
    }
    if (request.operation == TU_USER_LOOKUP || request.operation == TU_GROUP_LOOKUP) {
        const uint32_t allowed = request.operation == TU_USER_LOOKUP ? TU_USER_EXTENDED_GROUPS : 0;
        if ((request.flags & ~allowed) || request.purpose) {
            reply.error = EINVAL;
            return;
        }
        if (request.operation == TU_GROUP_LOOKUP) {
            const int slot = published.group(request.name);
            if (slot < 0) {
                reply.error = ENOENT;
                return;
            }
            reply.gid = published.groups[slot].gid;
            strcpy(reply.name, published.groups[slot].name);
            return;
        }
        const int slot = published.user(request.name);
        if (slot < 0) {
            reply.error = ENOENT;
            return;
        }
        const auto& account = published.accounts[slot];
        Decision description{};
        description.revision = published.revision;
        description.uid = account.uid;
        description.gid = account.gid;
        const int count = published.credentials(unsigned(slot), description.groups);
        if (count < 0) {
            reply.error = -count;
            return;
        }
        strcpy(description.name, account.name);
        strcpy(description.home, account.home);
        strcpy(description.shell, account.shell);
        describe(client, description, true);
        reply.terminal = client.context.terminal;
        reply.generation = client.context.generation;
        if (!reply.error && runtime.autologin && needs_setup == 0 && client.context.uid == 0 &&
            client.context.privileged_login_worker && client.context.terminal && account.uid == 0) {
            client.pending = static_cast<Decision&&>(description);
            client.pending_until = now() + 30000000000ull;
        }
        return;
    }
    if (degraded) {
        reply.error = EIO;
        return;
    }
    if (request.operation == TU_USER_AUTHENTICATE || session_login || key) {
        const uint32_t allowed =
            !remote && request.operation == TU_USER_AUTHENTICATE ? TU_USER_EXTENDED_GROUPS : 0;
        if ((request.flags & ~allowed) || request.purpose < TU_USER_LOGIN ||
            request.purpose > TU_USER_PASSWD) {
            reply.error = EINVAL;
            return;
        }
        if (remote && !key && !request.password[0]) {
            reply.error = EACCES;
            return;
        }
        auto decision = key ? Authenticator::ssh_account(published, request.name, utc_day())
                            : auth.authenticate(
                                  published, client.context,
                                  remote ? Purpose::remote_login : Purpose(request.purpose),
                                  request.name, request.password, now(), utc_day(), &client.recent);
        if (key && !decision.error &&
            !authorized_ssh_key(published.accounts[published.user(request.name)],
                                request.ssh_key_digest))
            decision.error = EACCES;
        describe(client, decision, remote || request.purpose != TU_USER_LOGIN);
        if (!reply.error) {
            reply.terminal = client.context.terminal;
            reply.generation = client.context.generation;
        }
        Lock commit(runtime.publication);
        runtime.lock();
        if (runtime.current->data.revision != published.revision || runtime.degraded) {
            reply = {};
            reply.version = TUNIX_USER_VERSION;
            reply.size = sizeof(reply);
            reply.sequence = request.sequence;
            reply.error = ESTALE;
            reply.revision = runtime.current->data.revision;
            client.recent = {};
        }
        if (session_login && !reply.error) {
            if (!decision.uid || decision.password_change_required) {
                reply.error = EACCES;
            } else {
                tunix_remote_identity_vector id{};
                id.version = 1;
                id.size = sizeof(id);
                id.process = client.peer.process;
                id.image = client.service_peer.image;
                id.pid = client.peer.pid;
                id.uid = decision.uid;
                id.gid = decision.gid;
                id.group_count = decision.groups.size();
                id.groups = uintptr_t(decision.groups.begin());
                memcpy(id.name, decision.name, sizeof(id.name));
                const long result = tunix_syscall6(TU_CAP_PROFILE, TU_CAP_ADMIT_SESSION_VECTOR,
                                                   uintptr_t(&id), 0, 0, 0, 0);
                if (result < 0)
                    reply.error = int(-result);
            }
        }
        if (!remote && !reply.error && request.purpose == TU_USER_LOGIN && !runtime.degraded &&
            runtime.current->data.revision == published.revision) {
            client.pending = static_cast<Decision&&>(decision);
            client.pending_until = now() + 30000000000ull;
        } else {
            client.pending = {};
            client.pending_until = 0;
        }
        if (!remote && !runtime.degraded && runtime.current->data.revision == published.revision &&
            decision.password_change_required && request.purpose == TU_USER_LOGIN) {
            client.change_uid = decision.subject;
            client.change_revision = published.revision;
            client.change_until = now() + 30000000000ull;
        } else {
            client.change_uid = UINT32_MAX;
            client.change_revision = client.change_until = 0;
        }
        runtime.unlock();
        return;
    }
    if (!request.revision || request.revision != published.revision) {
        reply.error = ESTALE;
        return;
    }
    const bool setup = request.operation == TU_USER_SETUP;
    const bool password_edit = request.operation == TU_USER_PASSWORD;
    const bool admin = !setup && Authenticator::administration_allowed(
                                     published, client.context, client.recent, now(), utc_day());
    if (!setup && !password_edit && !admin) {
        reply.error = EPERM;
        return;
    }
    VersionPin candidate{Version::create(&published)};
    if (!candidate.version) {
        reply.error = ENOMEM;
        return;
    }
    auto& snapshot = candidate.version->data;
    const bool create_home =
        request.operation == TU_USER_ADD && (request.flags & TU_USER_CREATE_HOME);
    int created = -1;
    bool delegated_edit = false;
    if (setup) {
        if (client.context.uid != 0 || !client.context.privileged_login_worker ||
            !client.context.terminal || !client.context.generation || needs_setup != 1) {
            reply.error = EPERM;
            return;
        }
        if (request.flags || !Database::name_valid(request.name) || !request.password[0] ||
            strcmp(request.password, request.new_password) || snapshot.user(request.name) >= 0) {
            reply.error = EINVAL;
            return;
        }
        const char* group_name = private_group(request.name);
        int group = snapshot.group(group_name);
        if (group < 0)
            group = snapshot.add_group(group_name);
        if (group < 0 || snapshot.groups[group].gid < tunix::accounts::login_min) {
            reply.error = group < 0 ? -group : EPERM;
            return;
        }
        char home[257];
        snprintf(home, sizeof(home), "/home/%s", request.name);
        const char* shell = !access("/usr/bin/zsh", X_OK) ? "/usr/bin/zsh"
                            : !access("/bin/sh", X_OK)    ? "/bin/sh"
                                                          : "/bin/bash";
        if (access(shell, X_OK)) {
            reply.error = ENOENT;
            return;
        }
        created = snapshot.add_user(request.name, snapshot.groups[group].gid, home, shell);
        if (created < 0) {
            reply.error = -created;
            return;
        }
        int admin = snapshot.group("admin");
        if (admin < 0)
            admin = snapshot.add_group("admin", IdClass::system);
        if (admin < 0 || (reply.error = snapshot.membership(request.name, "admin", true))) {
            if (admin < 0)
                reply.error = -admin;
            return;
        }
        if (password.generate(request.new_password, snapshot.accounts[created].hash,
                              runtime.config.password_cost)) {
            reply.error = errno;
            return;
        }
        const int64_t day = utc_day();
        if (day < 0) {
            reply.error = EIO;
            return;
        }
        snapshot.accounts[created].aging[0] = day;
    } else if (password_edit) {
        const int slot = snapshot.user(request.name);
        if (request.flags || slot < 0 || !request.new_password[0]) {
            reply.error = slot < 0 ? ENOENT : EINVAL;
            return;
        }
        if (client.context.uid == 0 && client.context.privileged_login_worker &&
            client.context.terminal && !client.context.login &&
            (client.change_uid != snapshot.accounts[slot].uid ||
             client.change_revision != snapshot.revision || now() >= client.change_until)) {
            reply.error = EPERM;
            return;
        }
        delegated_edit = client.context.uid && admin;
        if (client.context.uid != 0 && !delegated_edit) {
            const auto decision =
                auth.authenticate(snapshot, client.context, Purpose::change_password, request.name,
                                  request.password, now(), utc_day());
            if (decision.error) {
                reply.error = decision.error;
                return;
            }
        }
        const int64_t day = utc_day();
        if (day < 0) {
            reply.error = EIO;
            return;
        }
        if (password.generate(request.new_password, snapshot.accounts[slot].hash,
                              runtime.config.password_cost)) {
            reply.error = errno;
            return;
        }
        snapshot.accounts[slot].aging[0] = day;
    } else {
        reply.error = mutation(snapshot, request, client.attachment_fd);
        if (reply.error)
            return;
        delegated_edit = client.context.uid != 0;
        if (create_home)
            created = snapshot.user(request.name);
    }
    if (snapshot.revision == UINT64_MAX) {
        reply.error = EOVERFLOW;
        return;
    }
    ++snapshot.revision;
    Lock writer(runtime.publication);
    // With the writer gate held, current, the setup marker and degraded
    // state can only be changed here. Readers pin current under account_lock.
    if (runtime.current != pin.version || runtime.degraded) {
        reply.error = ESTALE;
    } else if (delegated_edit && !Authenticator::administration_allowed(
                                     published, client.context, client.recent, now(), utc_day())) {
        reply.error = EPERM;
    } else {
        publish_accounts(runtime, pin, candidate, setup, create_home, created, reply);
    }
    client.recent = {};
    client.change_uid = UINT32_MAX;
    client.change_revision = client.change_until = 0;
}

int admit(Runtime& runtime, int listener, control::PollArray& events) {
    if (!events.reserve(size_t(runtime.count) + 3))
        return ENOMEM;
    const int fd = tunix_service_accept(listener, SOCK_NONBLOCK | SOCK_CLOEXEC);
    if (fd < 0)
        return errno;
    if (!runtime.next_connection) {
        close(fd);
        return EOVERFLOW;
    }
    void* memory = malloc(sizeof(Conversation));
    if (!memory) {
        close(fd);
        return ENOMEM;
    }
    auto* client = new (memory) Conversation{};
    client->fd = fd;
    client->next_client = runtime.clients;
    runtime.clients = client;
    ++runtime.count;
    auto& peer = client->peer;
    socklen_t bytes = sizeof(peer);
    socklen_t service_bytes = sizeof(client->service_peer);
    if (getsockopt(fd, SOL_SOCKET, TUNIX_SO_LOGIN_PEER, &peer, &bytes) || bytes != sizeof(peer) ||
        peer.version != TUNIX_LOGIN_VERSION || peer.size != sizeof(peer) || !peer.process ||
        getsockopt(fd, SOL_SOCKET, TUNIX_SO_SERVICE_PEER, &client->service_peer, &service_bytes) ||
        service_bytes != sizeof(client->service_peer)) {
        retire(runtime, runtime.clients);
        return 0;
    }
    client->context = {
        peer.uid,        runtime.next_connection++, peer.terminal,
        peer.generation, peer.login.identity,       peer.uid == 0 && !peer.login.identity};
    client->deadline = now() + runtime.config.conversation_timeout;
    return 0;
}

// The queue lock decides whether the dispatcher can cancel a request or a
// worker already owns it. Finish executing jobs without the client socket.
bool disconnect(Runtime& runtime, Conversation& client) {
    close(client.fd);
    client.fd = -1;
    pthread_mutex_lock(&runtime.queue_lock);
    const auto phase = __atomic_load_n(&client.phase, __ATOMIC_ACQUIRE);
    if (phase == Phase::queued)
        runtime.jobs.remove(client);
    pthread_mutex_unlock(&runtime.queue_lock);
    return phase == Phase::executing;
}

bool dispatch(Runtime& runtime, Conversation& client, short event) {
    if (!event || client.fd < 0)
        return true;
    const auto phase = __atomic_load_n(&client.phase, __ATOMIC_ACQUIRE);
    if (event & (POLLHUP | POLLERR | POLLNVAL))
        return disconnect(runtime, client);
    if (phase == Phase::reading && (event & POLLIN)) {
        control::Received received;
        const auto bytes =
            control::receive(client.fd, &client.request, sizeof(client.request), received);
        if (bytes < 0 && (errno == EAGAIN || errno == EINTR))
            return true;
        // The first packet selects exactly one protocol for this endpoint.
        // Never interpret a settings grant as an account or sudo credential.
        static_assert(sizeof(tunix_settings_request) < sizeof(client.request));
        if (bytes == sizeof(tunix_settings_request)) {
            if (received.count || (!client.settings && client.next != 1))
                return false;
            if (!client.settings) {
                void* memory = malloc(sizeof(Settings));
                if (!memory)
                    return false;
                client.settings = new (memory) Settings{};
            }
            const bool ok = client.settings->receive(&client.request, client.next);
            explicit_bzero(&client.request, sizeof(client.request));
            if (!ok)
                return false;
        } else if (client.settings || bytes != sizeof(client.request) ||
                   !valid(client.request, client.next) ||
                   received.count !=
                       unsigned(client.request.operation == TU_USER_STORAGE_AUTHORIZE ||
                                ((client.request.operation == TU_USER_ADD ||
                                  client.request.operation == TU_USER_MODIFY) &&
                                 (client.request.flags & TU_GROUPS_SET) &&
                                 client.request.purpose))) {
            return false;
        }
        const auto operation = client.request.operation;
        client.attachment_fd = received.take();
        ++client.next; // Exhaustion closes the next request.
        tunix_login_peer requester{};
        const bool broker =
            operation == TU_USER_STORAGE_AUTHORIZE && storage_requester(runtime, client, requester);
        const auto rate_uid = broker ? requester.uid : client.peer.uid;
        const bool costly =
            (client.settings && client.settings->request.operation == TU_SETTINGS_UNLOCK &&
             rate_uid) ||
            ((operation == TU_USER_EXEC || operation == TU_USER_SUDO_CACHE) &&
             client.request.flags == TU_USER_VERIFY) ||
            operation == TU_USER_AUTHENTICATE || operation == TU_USER_UNLOCK ||
            operation == TU_USER_REMOTE_SESSION || operation == TU_USER_SSH_KEY_CHECK ||
            operation == TU_USER_SSH_KEY_VERIFIED || operation == TU_USER_PASSWORD ||
            (operation == TU_USER_STORAGE_AUTHORIZE && rate_uid);
        const auto time = now();
        if (costly && !runtime.rates.admit(rate_uid, time, runtime.config.rate_window,
                                           runtime.config.attempts)) {
            client.reply = {};
            client.reply.version = TUNIX_USER_VERSION;
            client.reply.size = sizeof(client.reply);
            client.reply.sequence = client.request.sequence;
            client.reply.error = EAGAIN;
            if (client.settings) {
                client.settings->reply.error = EAGAIN;
                explicit_bzero(&client.settings->request, sizeof(client.settings->request));
            }
            client.reply_after = time + runtime.config.denied_delay;
            if (client.attachment_fd >= 0)
                close(client.attachment_fd);
            client.attachment_fd = -1;
            explicit_bzero(&client.request, sizeof(client.request));
            __atomic_store_n(&client.phase, Phase::replying, __ATOMIC_RELEASE);
            return true;
        }
        client.deadline = time + runtime.config.conversation_timeout;
        Lock queue(runtime.queue_lock);
        __atomic_store_n(&client.phase, Phase::queued, __ATOMIC_RELEASE);
        runtime.jobs.push(client);
        pthread_cond_signal(&runtime.available);
    } else if (phase == Phase::replying && (event & POLLOUT)) {
        if (client.reply.error && client.reply_groups >= 0) {
            close(client.reply_groups);
            client.reply_groups = -1;
            client.reply.group_count = 0;
        }
        auto* panel = client.settings;
        const void* response = panel ? static_cast<void*>(&panel->reply) : &client.reply;
        const size_t size = panel ? sizeof(panel->reply) : sizeof(client.reply);
        const auto sent = control::send(client.fd, response, size, client.reply_groups);
        if (sent < 0 && (errno == EAGAIN || errno == EINTR))
            return true;
        if (sent != ssize_t(size))
            return false;
        if (client.reply_groups >= 0) {
            close(client.reply_groups);
            client.reply_groups = -1;
        }
        explicit_bzero(&client.request, sizeof(client.request));
        client.reply = {};
        client.deadline = now() + runtime.config.conversation_timeout;
        if (panel && panel->reply.until)
            client.deadline = panel->reply.until;
        __atomic_store_n(&client.phase, Phase::reading, __ATOMIC_RELEASE);
    }
    return true;
}

void* worker(void* context) {
    auto& runtime = *static_cast<Runtime*>(context);
    Authenticator auth;
    Password password;
    int startup = 0;
    if (auth.initialize(runtime.config.password_cost))
        startup = errno ? errno : EIO;
    pthread_mutex_lock(&runtime.queue_lock);
    if (startup && !runtime.startup_error)
        runtime.startup_error = startup;
    ++runtime.initialized;
    pthread_cond_broadcast(&runtime.available);
    pthread_mutex_unlock(&runtime.queue_lock);
    if (startup) {
        return reinterpret_cast<void*>(uintptr_t(startup));
    }
    for (;;) {
        pthread_mutex_lock(&runtime.queue_lock);
        while (runtime.jobs.empty() && !runtime.stopping)
            pthread_cond_wait(&runtime.available, &runtime.queue_lock);
        if (runtime.stopping) {
            pthread_mutex_unlock(&runtime.queue_lock);
            break;
        }
        auto* job = runtime.jobs.pop();
        __atomic_store_n(&job->phase, Phase::executing, __ATOMIC_RELEASE);
        pthread_mutex_unlock(&runtime.queue_lock);
        if (job->settings) {
            auto& settings = *job->settings;
            job->reply.error = settings.reply.error =
                settings_request(runtime, *job, auth, password);
            if (settings.reply.error) {
                settings.recent = {};
                settings.reply.until = 0;
            }
            explicit_bzero(&settings.request, sizeof(settings.request));
        } else {
            execute(runtime, *job, auth, password);
        }
        if (job->attachment_fd >= 0)
            close(job->attachment_fd);
        job->attachment_fd = -1;
        explicit_bzero(&job->request.password, sizeof(job->request.password));
        explicit_bzero(&job->request.new_password, sizeof(job->request.new_password));
        job->reply_after = job->reply.error == EACCES ? now() + runtime.config.denied_delay : now();
        __atomic_store_n(&job->phase, Phase::complete, __ATOMIC_RELEASE);
        tunix::service::SharedEvent{*runtime.completion}.publish();
    }
    return nullptr;
}
}

int run(uint64_t incarnation) {
    // A supervised job may retire between opening and writing its FIFO.
    if (signal(SIGPIPE, SIG_IGN) == SIG_ERR)
        return errno;
    // Keep the dispatcher and managed state off the thread stack.
    auto* memory = malloc(sizeof(Runtime));
    if (!memory)
        return ENOMEM;
    auto& runtime = *new (memory) Runtime{};

    struct Cleanup {
        Runtime& state;

        ~Cleanup() {
            while (state.clients)
                retire(state, state.clients);
            if (state.current)
                state.current->release();
            state.~Runtime();
            free(&state);
        }
    } cleanup{runtime};

    // Diagnostic-only output. Authentication still works with a read-only
    // log directory; never use an audit write as the authorization result.
    (void)mkdir("/var/log", 0755);
    runtime.incarnation = incarnation;
    runtime.current = Version::create();
    if (!runtime.current)
        return ENOMEM;
    int error = runtime.config.load();
    if (!error)
        error = runtime.store.open("/etc");
    if (!error)
        error = runtime.store.load(runtime.current->data);
    if (!error) {
        const int autologin = runtime.store.autologin();
        if (autologin < 0)
            error = -autologin;
        else
            runtime.autologin = autologin != 0;
    }
    if (!error) {
        runtime.needs_setup = runtime.store.needs_setup();
        if (runtime.needs_setup < 0)
            error = -runtime.needs_setup;
        else if (runtime.needs_setup && administrator_ready(runtime.current->data)) {
            error = runtime.store.finish_setup();
            if (!error)
                runtime.needs_setup = 0;
        }
    }
    if (error)
        return error;
    const int shared = tunix_shm_create(4096, O_CLOEXEC);
    if (shared < 0)
        return errno;
    runtime.completion = static_cast<tunix::service::EventState*>(
        mmap(nullptr, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, shared, 0));
    const int map_error = errno;
    close(shared);
    if (runtime.completion == MAP_FAILED)
        return map_error;
    new (runtime.completion) tunix::service::EventState{};
    const int listener =
        tunix_service_listen(3, "users", SOCK_SEQPACKET | SOCK_NONBLOCK, UINT32_MAX);
    if (listener < 0) {
        const int listen_error = errno;
        munmap(runtime.completion, 4096);
        return listen_error;
    }
    close(3);
    control::Workers threads;
    error = threads.start(runtime.config.workers, worker, &runtime);
    pthread_mutex_lock(&runtime.queue_lock);
    while (runtime.initialized != threads.started)
        pthread_cond_wait(&runtime.available, &runtime.queue_lock);
    if (!error)
        error = runtime.startup_error;
    pthread_mutex_unlock(&runtime.queue_lock);
    if (!error && write(5, "\1", 1) != 1)
        error = EIO;
    close(5);
    tunix::service::SharedEvent completed{*runtime.completion};
    control::PollArray events;
    uint64_t retry_admission = 0;
    while (!error) {
        const uint64_t expected = completed.observe();
        const uint64_t time = now();
        runtime.rates.expire(time);
        uint64_t deadline = time + runtime.config.conversation_timeout;
        // The dispatcher never waits behind an editor doing disk I/O.
        // Expiry is checked again at use, even if this cleanup was deferred.
        if (!pthread_mutex_trylock(&runtime.publication)) {
            runtime.sudo_cache.expire(time);
            if (runtime.sudo_cache.deadline() < deadline)
                deadline = runtime.sudo_cache.deadline();
            pthread_mutex_unlock(&runtime.publication);
        }
        if (retry_admission > time && retry_admission < deadline)
            deadline = retry_admission;
        if (runtime.rates.deadline() < deadline)
            deadline = runtime.rates.deadline();
        events.data[0] = {4, POLLIN | POLLHUP, 0};
        events.data[1] = {retry_admission > time ? -1 : listener, POLLIN, 0};
        unsigned used = 2;
        for (auto** link = &runtime.clients; auto* client = *link;) {
            auto phase = __atomic_load_n(&client->phase, __ATOMIC_ACQUIRE);
            if (phase == Phase::complete && client->fd >= 0) {
                phase = Phase::replying;
                __atomic_store_n(&client->phase, phase, __ATOMIC_RELEASE);
            }
            if (client->fd >= 0 && time >= client->deadline && !disconnect(runtime, *client)) {
                retire(runtime, *link);
                continue;
            }
            if (client->fd < 0) {
                if (phase == Phase::complete) {
                    retire(runtime, *link);
                    continue;
                }
                link = &client->next_client;
                continue;
            }
            short flags = phase == Phase::reading ? POLLIN : 0;
            if (phase == Phase::replying) {
                if (time >= client->reply_after)
                    flags = POLLOUT;
                else if (client->reply_after < deadline)
                    deadline = client->reply_after;
            }
            if (client->fd >= 0 && client->deadline < deadline)
                deadline = client->deadline;
            events.data[used++] = {client->fd, flags, 0};
            link = &client->next_client;
        }
        bool awakened = false;
        if (completed.wait(expected, events.data, used, deadline, awakened) < 0) {
            if (errno == EINTR)
                continue;
            error = errno;
            break;
        }
        if (events.data[0].revents)
            break;
        unsigned i = 2;
        for (auto** link = &runtime.clients; auto* client = *link;) {
            if (client->fd >= 0 && !dispatch(runtime, *client, events.data[i++].revents))
                retire(runtime, *link);
            else
                link = &client->next_client;
        }
        // Keep the readiness snapshot stable during dispatch. This batch limits
        // work per pass while pending arrivals can use the listener backlog.
        if (events.data[1].revents & POLLIN)
            for (unsigned accepted = 0; accepted < accept_batch; ++accepted) {
                const auto status = admit(runtime, listener, events);
                if (status) {
                    if (status != EAGAIN && status != EINTR)
                        retry_admission = now() + control::admission_retry_ns;
                    break;
                }
            }
    }
    close(listener);
    pthread_mutex_lock(&runtime.queue_lock);
    runtime.stopping = true;
    pthread_cond_broadcast(&runtime.available);
    pthread_mutex_unlock(&runtime.queue_lock);
    const int joined = threads.join();
    if (!error)
        error = joined;
    munmap(runtime.completion, 4096);
    return error;
}
}
