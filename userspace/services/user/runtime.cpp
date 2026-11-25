#include "runtime.hpp"
#include "../control_packet.hpp"
#include "config.hpp"
#include "sessions.hpp"
#include <tunix/network_service.h>
#include <tunix/storage.h>
#include <tunix/cap_profile.h>
#include <sys/ioctl.h>
#include "../shared_event.hpp"
#include <tunix/ipc.h>
#include <pthread.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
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
constexpr unsigned connections = 24, maximum_workers = 4;
enum class Phase : uint32_t { free, reading, queued, executing, complete, replying };

struct Conversation {
    int fd = -1;
    int requester_proof = -1; ///< Immutable kernel-made storage requester proof.
    Phase phase = Phase::free;
    tunix_login_peer peer{};
    tunix_service_peer service_peer{};
    Context context{};
    uint64_t next = 1, deadline = 0, reply_after = 0;
    RecentAuthentication recent{};
    uint32_t change_uid = UINT32_MAX;
    uint64_t change_revision = 0, change_until = 0;
    Decision pending{};
    uint64_t pending_until = 0;
    tunix_user_request request{};
    tunix_user_reply reply{};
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
        return base ? new (memory) Version{1, *base} : new (memory) Version{};
    }

    void retain() { __atomic_add_fetch(&references, 1u, __ATOMIC_RELAXED); }
    void release() {
        if (__atomic_sub_fetch(&references, 1u, __ATOMIC_ACQ_REL))
            return;
        explicit_bzero(&data, sizeof(data));
        this->~Version();
        free(this);
    }
};

struct VersionPin {
    Version* version;
    ~VersionPin() { if (version) version->release(); }
};

struct Lock {
    pthread_mutex_t& mutex;
    explicit Lock(pthread_mutex_t& m) : mutex(m) { pthread_mutex_lock(&mutex); }
    ~Lock() { pthread_mutex_unlock(&mutex); }
};

struct Runtime {
    Config config;
    Store store;
    Version* current = nullptr;
    int needs_setup = 0;
    // Serialize edits and final authorization checks. Ordinary status and
    // roster queries can observe the prior revision throughout store I/O.
    pthread_mutex_t publication = PTHREAD_MUTEX_INITIALIZER;
    Sessions sessions;
    uint64_t incarnation = 0;
    bool autologin = false;
    pthread_mutex_t account_lock = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_t queue_lock = PTHREAD_MUTEX_INITIALIZER;
    pthread_cond_t available = PTHREAD_COND_INITIALIZER;
    bool stopping = false, degraded = false;

    struct Rate {
        uint32_t uid = UINT32_MAX;
        unsigned attempts = 0;
        uint64_t since = 0;
    } rates[64];

    Conversation clients[connections];
    tunix::service::EventState* completion = nullptr;
    uint64_t next_connection = 1;
    unsigned queue_cursor = 0, initialized = 0;
    int startup_error = 0;

    void lock() {
        pthread_mutex_lock(&account_lock);
    }

    void unlock() {
        pthread_mutex_unlock(&account_lock);
    }
};

void wipe(Conversation& conversation) {
    if (conversation.fd >= 0)
        close(conversation.fd);
    if (conversation.requester_proof >= 0)
        close(conversation.requester_proof);
    conversation.requester_proof = -1;
    explicit_bzero(&conversation.request, sizeof(conversation.request));
    conversation.fd = -1;
    conversation.peer = {};
    conversation.service_peer = {};
    conversation.context = {};
    conversation.next = 1;
    conversation.deadline = conversation.reply_after = 0;
    conversation.recent = {};
    conversation.pending = {};
    conversation.pending_until = 0;
    conversation.change_uid = UINT32_MAX;
    conversation.change_revision = conversation.change_until = 0;
    conversation.reply = {};
    __atomic_store_n(&conversation.phase, Phase::free, __ATOMIC_RELEASE);
}

void describe(tunix_user_reply& reply, const Decision& decision) {
    reply.error = decision.error;
    reply.password_change_required = decision.password_change_required;
    reply.revision = decision.revision;
    if (decision.error)
        return;
    reply.uid = decision.uid;
    reply.gid = decision.gid;
    reply.group_count = decision.group_count;
    memcpy(reply.groups, decision.groups, sizeof(reply.groups));
    strcpy(reply.name, decision.name);
    strcpy(reply.home, decision.home);
    strcpy(reply.shell, decision.shell);
}

int mutation(Database& db, const tunix_user_request& request) {
    const int slot = db.user(request.name);
    switch (request.operation) {
    case TU_USER_ADD: {
        if (request.flags & ~TU_USER_CREATE_HOME)
            return EINVAL;
        uint32_t gid = request.gid;
        if (gid == UINT32_MAX) {
            const int group = db.add_group(request.name);
            if (group < 0)
                return -group;
            gid = db.groups[group].gid;
        }
        const int result = db.add_user(request.name, gid, request.home, request.shell);
        if (result < 0)
            return -result;
        strcpy(db.accounts[result].description, request.description);
        return 0;
    }
    case TU_USER_MODIFY: {
        constexpr unsigned fields = TU_USER_EDIT_NAME | TU_USER_EDIT_HOME | TU_USER_EDIT_SHELL |
                                    TU_USER_EDIT_DESCRIPTION | TU_USER_EDIT_GROUP |
                                    TU_USER_EDIT_LOCK | TU_USER_EDIT_UNLOCK;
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
        return db.validate();
    }
    case TU_USER_DELETE:
        return request.flags ? EINVAL : db.remove_user(request.name);
    case TU_GROUP_ADD: {
        if (request.flags)
            return EINVAL;
        const int result = db.add_group(request.name);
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
    for (unsigned i = 0; i < account_capacity; ++i)
        if (db.accounts[i].used && db.accounts[i].uid >= 1000 && db.administrator(i) &&
            Password::admitted(db.accounts[i].hash))
            return true;
    return false;
}

bool storage_requester(const Runtime& runtime, const Conversation& client, tunix_login_peer& requester) {
    const auto& service = client.service_peer;
    if (service.role != TU_ROLE_STORAGE || service.flags != TUNIX_SERVICE_PEER_DELEGATED ||
        !service.incarnation || !service.image || service.provider != runtime.incarnation ||
        client.requester_proof < 0)
        return false;
    tunix_storage_requester proof{};
    if (ioctl(client.requester_proof, TUNIX_STORAGE_REQUESTER, &proof) ||
        proof.version != TUNIX_STORAGE_VERSION || proof.size != sizeof(proof) ||
        proof.provider != service.incarnation || proof.image != service.image)
        return false;
    requester = proof.requester;
    return requester.version == TUNIX_LOGIN_VERSION && requester.size == sizeof(requester) && requester.process;
}

void execute(Runtime& runtime, Conversation& client, Authenticator& auth,
             Password& password) {
    auto& request = client.request;
    auto& reply = client.reply;
    reply = {};
    reply.version = TUNIX_USER_VERSION;
    reply.size = sizeof(reply);
    reply.sequence = request.sequence;
    // A remote rendezvous admits only the reviewed authentication methods. Console
    // autologin, setup, session registration and account mutation have separate
    // authority even when the daemon happens to run as uid zero.
    const bool remote = client.service_peer.flags & TUNIX_SERVICE_PEER_REMOTE_AUTH;
    const bool monitor = remote && (client.service_peer.flags & TUNIX_SERVICE_PEER_SESSION_MONITOR);
    const bool key = request.operation == TU_USER_SSH_KEY_CHECK ||
                     request.operation == TU_USER_SSH_KEY_VERIFIED;
    const bool session_login = request.operation == TU_USER_REMOTE_SESSION ||
                               request.operation == TU_USER_SSH_KEY_VERIFIED;
    if ((session_login || key) && !monitor) {
        reply.error = EPERM;
        return;
    }
    if (remote && (client.service_peer.provider != runtime.incarnation ||
        client.service_peer.incarnation != client.peer.process ||
        (!session_login && !key && request.operation != TU_USER_AUTHENTICATE) || request.purpose != TU_USER_LOGIN)) {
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
    if (request.operation == TU_USER_STORAGE_AUTHORIZE) {
        tunix_login_peer principal{};
        if (degraded || request.flags || request.purpose ||
            !storage_requester(runtime, client, principal)) {
            reply.error = degraded ? EIO : EPERM;
            return;
        }
        const Context context{principal.uid, client.context.connection, principal.terminal,
                              principal.generation, principal.login.identity, false};
        RecentAuthentication recent{};
        if (principal.uid) {
            const auto decision = auth.authenticate(published, context, Purpose::elevate, "root",
                                                    request.password, now(), utc_day(), &recent);
            describe(reply, decision);
            if (decision.error) return;
        }
        Lock commit(runtime.publication);
        runtime.lock();
        if (runtime.current->data.revision != published.revision || runtime.degraded)
            reply.error = ESTALE;
        else if (!Authenticator::administration_allowed(runtime.current->data, context, recent, now(), utc_day()))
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
            now() >= client.pending_until || request.flags || request.purpose) {
            reply.error = EPERM;
            return;
        }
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
                describe(reply, client.pending);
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
        if (request.flags || request.purpose) {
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
        description.group_count = unsigned(count);
        strcpy(description.name, account.name);
        strcpy(description.home, account.home);
        strcpy(description.shell, account.shell);
        describe(reply, description);
        reply.terminal = client.context.terminal;
        reply.generation = client.context.generation;
        if (runtime.autologin && needs_setup == 0 && client.context.uid == 0 &&
            client.context.privileged_login_worker && client.context.terminal && account.uid == 0) {
            client.pending = description;
            client.pending_until = now() + 30000000000ull;
        }
        return;
    }
    if (degraded) {
        reply.error = EIO;
        return;
    }
    if (request.operation == TU_USER_AUTHENTICATE || session_login || key) {
        if (request.flags || request.purpose < TU_USER_LOGIN || request.purpose > TU_USER_PASSWD) {
            reply.error = EINVAL;
            return;
        }
        if (remote && !key && !request.password[0]) {
            reply.error = EACCES;
            return;
        }
        auto decision = key ? Authenticator::ssh_account(published, request.name, utc_day())
                            : auth.authenticate(published, client.context,
                                      remote ? Purpose::remote_login : Purpose(request.purpose),
                                      request.name, request.password, now(), utc_day(), &client.recent);
        if (key && !decision.error &&
            !authorized_ssh_key(published.accounts[published.user(request.name)], request.ssh_key_digest))
            decision.error = EACCES;
        describe(reply, decision);
        if (!decision.error) {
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
                tunix_remote_identity id{};
                id.process = client.peer.process;
                id.image = client.service_peer.image;
                id.pid = client.peer.pid;
                id.uid = decision.uid;
                id.gid = decision.gid;
                id.group_count = decision.group_count;
                memcpy(id.groups, decision.groups, sizeof(id.groups));
                memcpy(id.name, decision.name, sizeof(id.name));
                const long result = tunix_syscall6(TU_CAP_PROFILE, TU_CAP_ADMIT_SESSION,
                                                   uintptr_t(&id), 0, 0, 0, 0);
                if (result < 0)
                    reply.error = int(-result);
            }
        }
        if (!remote && !decision.error && request.purpose == TU_USER_LOGIN && !runtime.degraded &&
            runtime.current->data.revision == published.revision) {
            client.pending = decision;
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
        int group = snapshot.group(request.name);
        if (group < 0)
            group = snapshot.add_group(request.name);
        if (group < 0 || snapshot.groups[group].gid < 1000) {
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
            admin = snapshot.add_group("admin");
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
        reply.error = mutation(snapshot, request);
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
    } else if (delegated_edit &&
               !Authenticator::administration_allowed(published, client.context,
                                                      client.recent, now(), utc_day())) {
        reply.error = EPERM;
    } else {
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
            int recovery = runtime.store.recover_home(commit == Store::Commit::unchanged
                                                       ? published : snapshot);
            if (!recovery && !error && setup)
                recovery = runtime.store.finish_setup();
            if (recovery) {
                damaged = true;
                if (!error) error = recovery;
            }
        }

        runtime.lock();
        if (commit != Store::Commit::unchanged) {
            runtime.current = candidate.version;
            candidate.version = nullptr; // Transfer the editor's reference.
            pin.version->release(); // The worker's read pin still owns the old revision.
            if (!error && setup) runtime.needs_setup = 0;
        }
        runtime.degraded = damaged;
        reply.error = error;
        reply.flags = damaged ? TU_USER_DEGRADED : 0;
        reply.revision = runtime.current->data.revision;
        runtime.unlock();
    }
    client.recent = {};
    client.change_uid = UINT32_MAX;
    client.change_revision = client.change_until = 0;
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
        Conversation* job = nullptr;
        while (!job && !runtime.stopping) {
            for (unsigned step = 0; step < connections; ++step) {
                const unsigned index = (runtime.queue_cursor + step) % connections;
                if (__atomic_load_n(&runtime.clients[index].phase, __ATOMIC_ACQUIRE) ==
                    Phase::queued) {
                    job = &runtime.clients[index];
                    runtime.queue_cursor = (index + 1) % connections;
                    __atomic_store_n(&job->phase, Phase::executing, __ATOMIC_RELEASE);
                    break;
                }
            }
            if (!job)
                pthread_cond_wait(&runtime.available, &runtime.queue_lock);
        }
        const bool stop = runtime.stopping;
        pthread_mutex_unlock(&runtime.queue_lock);
        if (stop)
            break;
        execute(runtime, *job, auth, password);
        if (job->requester_proof >= 0) close(job->requester_proof);
        job->requester_proof = -1;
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

    // Construct the large bounded state on the heap, not a kernel-sized stack.
    auto* memory = malloc(sizeof(Runtime));
    if (!memory)
        return ENOMEM;
    auto& runtime = *new (memory) Runtime{};

    struct Cleanup {
        Runtime& state;

        ~Cleanup() {
            for (auto& client : state.clients)
                explicit_bzero(&client.request, sizeof(client.request));
            if (state.current) state.current->release();
            state.~Runtime();
            free(&state);
        }
    } cleanup{runtime};

    runtime.incarnation = incarnation;
    runtime.current = Version::create();
    if (!runtime.current) return ENOMEM;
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
            if (!error) runtime.needs_setup = 0;
        }
    }
    if (error)
        return error;
    const int shared = tunix_shm_create(4096, O_CLOEXEC);
    if (shared < 0)
        return errno;
    runtime.completion = static_cast<tunix::service::EventState*>(
        mmap(nullptr, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, shared, 0));
    close(shared);
    if (runtime.completion == MAP_FAILED)
        return errno;
    new (runtime.completion) tunix::service::EventState{};
    const int listener = tunix_service_listen(3, "users", SOCK_SEQPACKET | SOCK_NONBLOCK, 8);
    if (listener < 0)
        return errno;
    close(3);
    pthread_t threads[maximum_workers]{};
    unsigned started = 0;
    for (; started < runtime.config.workers; ++started)
        if ((error = pthread_create(&threads[started], nullptr, worker, &runtime)))
            break;
    pthread_mutex_lock(&runtime.queue_lock);
    while (runtime.initialized != started)
        pthread_cond_wait(&runtime.available, &runtime.queue_lock);
    if (!error)
        error = runtime.startup_error;
    pthread_mutex_unlock(&runtime.queue_lock);
    if (!error && write(5, "\1", 1) != 1)
        error = EIO;
    close(5);
    tunix::service::SharedEvent completed{*runtime.completion};
    while (!error) {
        const uint64_t expected = completed.observe();
        const uint64_t time = now();
        uint64_t deadline = time + runtime.config.conversation_timeout;
        pollfd events[connections + 2]{};
        for (auto& event : events)
            event.fd = -1;
        events[0] = {4, POLLIN | POLLHUP, 0};
        events[1] = {listener, POLLIN, 0};
        for (unsigned i = 0; i < connections; ++i) {
            auto& client = runtime.clients[i];
            auto phase = __atomic_load_n(&client.phase, __ATOMIC_ACQUIRE);
            if (phase == Phase::complete) {
                if (client.fd < 0) {
                    wipe(client);
                    continue;
                }
                phase = Phase::replying;
                __atomic_store_n(&client.phase, phase, __ATOMIC_RELEASE);
            }
            if (client.fd >= 0 && time >= client.deadline) {
                close(client.fd);
                client.fd = -1;
                if (phase != Phase::queued && phase != Phase::executing) {
                    wipe(client);
                    continue;
                }
            }
            if (client.fd < 0)
                continue;
            short flags = phase == Phase::reading ? POLLIN : 0;
            if (phase == Phase::replying) {
                if (time >= client.reply_after)
                    flags = POLLOUT;
                else if (client.reply_after < deadline)
                    deadline = client.reply_after;
            }
            if (client.deadline < deadline)
                deadline = client.deadline;
            events[i + 2] = {client.fd, flags, 0};
        }
        bool awakened = false;
        if (completed.wait(expected, events, connections + 2, deadline, awakened) < 0 &&
            errno != EINTR) {
            error = errno;
            break;
        }
        if (events[0].revents)
            break;
        if (events[1].revents & POLLIN) {
            for (unsigned accepted = 0; accepted < 4; ++accepted) {
                const int fd = tunix_service_accept(listener, SOCK_NONBLOCK | SOCK_CLOEXEC);
                if (fd < 0)
                    break;
                Conversation* client = nullptr;
                for (auto& candidate : runtime.clients)
                    if (__atomic_load_n(&candidate.phase, __ATOMIC_ACQUIRE) == Phase::free) {
                        client = &candidate;
                        break;
                    }
                tunix_login_peer peer{};
                socklen_t bytes = sizeof(peer);
                if (!client || !runtime.next_connection ||
                    getsockopt(fd, SOL_SOCKET, TUNIX_SO_LOGIN_PEER, &peer, &bytes) ||
                    bytes != sizeof(peer) || peer.version != TUNIX_LOGIN_VERSION ||
                    peer.size != sizeof(peer) || !peer.process) {
                    close(fd);
                    continue;
                }
                client->fd = fd;
                client->peer = peer;
                socklen_t service_bytes = sizeof(client->service_peer);
                if (getsockopt(fd, SOL_SOCKET, TUNIX_SO_SERVICE_PEER, &client->service_peer,
                               &service_bytes) ||
                    service_bytes != sizeof(client->service_peer)) {
                    wipe(*client);
                    continue;
                }
                client->context = {peer.uid,
                                   runtime.next_connection++,
                                   peer.terminal,
                                   peer.generation,
                                   peer.login.identity,
                                   peer.uid == 0 && !peer.login.identity};
                client->deadline = now() + runtime.config.conversation_timeout;
                __atomic_store_n(&client->phase, Phase::reading, __ATOMIC_RELEASE);
            }
        }
        for (unsigned i = 0; i < connections; ++i) {
            auto& client = runtime.clients[i];
            if (client.fd < 0)
                continue;
            auto phase = __atomic_load_n(&client.phase, __ATOMIC_ACQUIRE);
            const short event = events[i + 2].revents;
            if (event & (POLLHUP | POLLERR | POLLNVAL)) {
                close(client.fd);
                client.fd = -1;
                if (phase != Phase::queued && phase != Phase::executing)
                    wipe(client);
                continue;
            }
            if (phase == Phase::reading && (event & POLLIN)) {
                control::Received received;
                const auto bytes = control::receive(client.fd, &client.request, sizeof(client.request), received);
                if (bytes < 0 && (errno == EAGAIN || errno == EINTR))
                    continue;
                if (bytes != sizeof(client.request) || !valid(client.request, client.next) ||
                    received.count != (client.request.operation == TU_USER_STORAGE_AUTHORIZE ? 1u : 0u)) {
                    wipe(client);
                    continue;
                }
                client.requester_proof = received.take();
                ++client.next; // Exhaustion closes the next request; never wrap and reuse.
                tunix_login_peer requester{};
                const bool broker = client.request.operation == TU_USER_STORAGE_AUTHORIZE &&
                                    storage_requester(runtime, client, requester);
                const auto rate_uid = broker ? requester.uid : client.peer.uid;
                if (client.request.operation == TU_USER_AUTHENTICATE ||
                    client.request.operation == TU_USER_REMOTE_SESSION ||
                    client.request.operation == TU_USER_SSH_KEY_CHECK ||
                    client.request.operation == TU_USER_SSH_KEY_VERIFIED ||
                    client.request.operation == TU_USER_PASSWORD ||
                    (client.request.operation == TU_USER_STORAGE_AUTHORIZE && rate_uid)) {
                    // Rate state is dispatcher-owned. Bound costly work before
                    // entering the shared worker queue; reconnect cannot reset it.
                    Runtime::Rate* rate = nullptr;
                    const auto time = now();
                    for (auto& candidate : runtime.rates)
                        if (candidate.uid == rate_uid) {
                            rate = &candidate;
                            break;
                        }
                    if (!rate)
                        for (auto& candidate : runtime.rates)
                            if (candidate.uid == UINT32_MAX ||
                                time - candidate.since >= runtime.config.rate_window) {
                                rate = &candidate;
                                candidate = {rate_uid, 0, time};
                                break;
                            }
                    if (rate && time - rate->since >= runtime.config.rate_window)
                        *rate = {rate_uid, 0, time};
                    if (!rate || rate->attempts >= runtime.config.attempts) {
                        client.reply = {};
                        client.reply.version = TUNIX_USER_VERSION;
                        client.reply.size = sizeof(client.reply);
                        client.reply.sequence = client.request.sequence;
                        client.reply.error = EAGAIN;
                        client.reply_after = time + runtime.config.denied_delay;
                        if (client.requester_proof >= 0) close(client.requester_proof);
                        client.requester_proof = -1;
                        explicit_bzero(&client.request, sizeof(client.request));
                        __atomic_store_n(&client.phase, Phase::replying, __ATOMIC_RELEASE);
                        continue;
                    }
                    ++rate->attempts;
                }
                client.deadline = now() + runtime.config.conversation_timeout;
                pthread_mutex_lock(&runtime.queue_lock);
                __atomic_store_n(&client.phase, Phase::queued, __ATOMIC_RELEASE);
                pthread_cond_signal(&runtime.available);
                pthread_mutex_unlock(&runtime.queue_lock);
            } else if (phase == Phase::replying && (event & POLLOUT)) {
                const auto sent = send(client.fd, &client.reply, sizeof(client.reply),
                                       MSG_DONTWAIT | MSG_NOSIGNAL);
                if (sent < 0 && (errno == EAGAIN || errno == EINTR))
                    continue;
                if (sent != sizeof(client.reply)) {
                    wipe(client);
                    continue;
                }
                explicit_bzero(&client.request, sizeof(client.request));
                client.reply = {};
                client.deadline = now() + runtime.config.conversation_timeout;
                __atomic_store_n(&client.phase, Phase::reading, __ATOMIC_RELEASE);
            }
        }
    }
    close(listener);
    pthread_mutex_lock(&runtime.queue_lock);
    runtime.stopping = true;
    pthread_cond_broadcast(&runtime.available);
    pthread_mutex_unlock(&runtime.queue_lock);
    for (unsigned i = 0; i < started; ++i) {
        void* result = nullptr;
        pthread_join(threads[i], &result);
        if (result && !error)
            error = int(uintptr_t(result));
    }
    for (auto& client : runtime.clients)
        wipe(client);
    munmap(runtime.completion, 4096);
    return error;
}
}
