// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

/* Production storage syscalls on a mounted disposable root and a scratch disk. */
#include <tunix/storage.h>
#include <tunix/storage_service.h>
#include <tunix/user_service.h>
#include <tunix/ipc.h>
#include <tunix/hardware_info.h>
#include <tunix/capability.h>
#include <tunix/mount.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <sys/socket.h>
#include <signal.h>
#include <time.h>
#include <poll.h>

#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            printf("Storage failure line=%u errno=%d: %s\n", __LINE__, errno, #x);                 \
            exit(74);                                                                              \
        }                                                                                          \
    } while (0)

static struct tunix_storage_request request(unsigned op, int fd) {
    struct tunix_storage_request r = {0};
    r.version = TUNIX_STORAGE_VERSION;
    r.size = sizeof(r);
    r.operation = op;
    r.handle = fd;
    return r;
}

static int action(unsigned op, int fd) {
    struct tunix_storage_request r = request(op, fd);
    return tunix_storage_control(&r);
}

static int grant(uint64_t disk, uint64_t sectors) {
    struct tunix_storage_request r = request(TU_STORAGE_OPEN, -1);
    r.device = disk;
    r.rights = TU_STORAGE_RIGHTS;
    r.sectors = sectors;
    r.slots[0] = r.slots[1] = UINT64_MAX;
    return tunix_storage_control(&r);
}

static int io(int fd, unsigned mode) {
    struct tunix_storage_request r = request(TU_STORAGE_IO, fd);
    r.flags = mode;
    return tunix_storage_control(&r);
}

static int narrow(int fd, unsigned part, unsigned rights, uint64_t first, uint64_t sectors,
                  uint64_t slots) {
    struct tunix_storage_request r = request(TU_STORAGE_NARROW, fd);
    r.device = 2;
    r.partition = part;
    r.rights = rights;
    r.first = first;
    r.sectors = sectors;
    r.slots[0] = slots;
    return tunix_storage_control(&r);
}

static int broker(unsigned kind, uint64_t disk, unsigned partition, unsigned access, int* error) {
    const char* scope = getenv("TUNIX_STORAGE_FD");
    CHECK(scope && atoi(scope) >= 3);
    struct tunix_storage_service_request r = {0};
    r.operation = TU_STORAGE_BROKER_OPEN;
    r.kind = kind;
    r.device = disk;
    r.partition = partition;
    r.access = access;
    if (kind == TU_STORAGE_BROKER_EDIT)
        r.slots[0] = r.slots[1] = UINT64_MAX;
    struct tunix_storage_service_reply reply;
    int fd = -1;
    CHECK(!tunix_storage_service_call(atoi(scope), &r, &reply, -1, &fd));
    *error = reply.error;
    if (reply.error)
        printf("Storage broker response uid=%u kind=%u error=%d\n", getuid(), kind, reply.error);
    CHECK(reply.ready && reply.device == disk && (reply.error ? fd == -1 : fd >= 0));
    return fd;
}

/* Ordinary root is not an attested broker. A genuine transferred FD cannot
 * turn this direct account-service call into an authorization decision. */
static void reject_forged_authorization(int proof) {
    const char* scope = getenv("TUNIX_USER_FD");
    CHECK(scope);
    int connection = tunix_service_connect(atoi(scope), "users", SOCK_CLOEXEC);
    CHECK(connection >= 0);
    struct tunix_user_request request = {0};
    request.version = TUNIX_USER_VERSION;
    request.size = sizeof(request);
    request.sequence = 1;
    request.operation = TU_USER_STORAGE_AUTHORIZE;
    struct iovec payload = {&request, sizeof(request)};

    union {
        struct cmsghdr align;
        unsigned char bytes[CMSG_SPACE(sizeof(int))];
    } ancillary;

    memset(&ancillary, 0, sizeof(ancillary));
    struct msghdr message = {0};
    message.msg_iov = &payload;
    message.msg_iovlen = 1;
    message.msg_control = ancillary.bytes;
    message.msg_controllen = sizeof(ancillary);
    struct cmsghdr* header = CMSG_FIRSTHDR(&message);
    header->cmsg_level = SOL_SOCKET;
    header->cmsg_type = SCM_RIGHTS;
    header->cmsg_len = CMSG_LEN(sizeof(proof));
    memcpy(CMSG_DATA(header), &proof, sizeof(proof));
    CHECK(sendmsg(connection, &message, 0) == sizeof(request));
    struct tunix_user_reply reply;
    CHECK(recv(connection, &reply, sizeof(reply), MSG_TRUNC) == sizeof(reply) &&
          reply.error == EPERM);
    CHECK(!close(connection));
}

static void put32(unsigned char* bytes, uint32_t value) {
    for (unsigned i = 0; i < 4; ++i)
        bytes[i] = value >> (8 * i);
}

/* Explicitly transfer one scoped description to a confined, nonroot child.
 * Neither identity nor a path name can recreate this authority in the child. */
static void transfer_reader(int reader) {
    int sockets[2];
    CHECK(!socketpair(AF_UNIX, SOCK_SEQPACKET, 0, sockets));
    fflush(stdout);
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        close(sockets[0]);
        close(reader);
        CHECK(!setgid(1000) && !setuid(1000) && !tunix_cap_enter());
        char value;
        struct iovec payload = {&value, 1};

        union {
            struct cmsghdr align;
            unsigned char bytes[CMSG_SPACE(sizeof(int))];
        } ancillary;

        memset(&ancillary, 0, sizeof(ancillary));
        struct msghdr message = {0};
        message.msg_iov = &payload;
        message.msg_iovlen = 1;
        message.msg_control = ancillary.bytes;
        message.msg_controllen = sizeof(ancillary);
        CHECK(recvmsg(sockets[1], &message, 0) == 1);
        struct cmsghdr* header = CMSG_FIRSTHDR(&message);
        CHECK(header && header->cmsg_level == SOL_SOCKET && header->cmsg_type == SCM_RIGHTS);
        int fd;
        memcpy(&fd, CMSG_DATA(header), sizeof(fd));
        char bytes[32] = {0};
        CHECK(pread(fd, bytes, 20, 0) == 20 && !memcmp(bytes, "scoped storage data\n", 20));
        CHECK(fcntl(fd, F_GETFD) & FD_CLOEXEC);
        CHECK(grant(2, 65536) == -1 && errno == EPERM);
        int error;
        CHECK(broker(TU_STORAGE_BROKER_PROBE, 2, 0, 0, &error) == -1 &&
              (error == EACCES || error == EPERM));
        CHECK(!close(fd) && !close(sockets[1]));
        _exit(0);
    }
    CHECK(!close(sockets[1]));
    char value = 'R';
    struct iovec payload = {&value, 1};

    union {
        struct cmsghdr align;
        unsigned char bytes[CMSG_SPACE(sizeof(int))];
    } ancillary;

    memset(&ancillary, 0, sizeof(ancillary));
    struct msghdr message = {0};
    message.msg_iov = &payload;
    message.msg_iovlen = 1;
    message.msg_control = ancillary.bytes;
    message.msg_controllen = sizeof(ancillary);
    struct cmsghdr* header = CMSG_FIRSTHDR(&message);
    header->cmsg_level = SOL_SOCKET;
    header->cmsg_type = SCM_RIGHTS;
    header->cmsg_len = CMSG_LEN(sizeof(reader));
    memcpy(CMSG_DATA(header), &reader, sizeof(reader));
    CHECK(sendmsg(sockets[0], &message, 0) == 1);
    int status;
    CHECK(waitpid(child, &status, 0) == child && !status && !close(sockets[0]));
}

/* Each account command uses a fresh broker-stamped conversation. */
static struct tunix_user_reply account_call(struct tunix_user_request* r) {
    int fd = tunix_service_connect(atoi(getenv("TUNIX_USER_FD")), "users", SOCK_CLOEXEC);
    CHECK(fd >= 0);
    r->version = TUNIX_USER_VERSION;
    r->size = sizeof(*r);
    r->sequence = 1;
    CHECK(send(fd, r, sizeof(*r), 0) == sizeof(*r));
    struct tunix_user_reply reply;
    CHECK(recv(fd, &reply, sizeof(reply), MSG_TRUNC) == sizeof(reply) && !close(fd));
    explicit_bzero(r, sizeof(*r));
    CHECK(!reply.error);
    return reply;
}

static void administrator(void) {
    struct tunix_user_request r = {0};
    r.operation = TU_USER_STATUS;
    struct tunix_user_reply status = account_call(&r);
    r.operation = TU_GROUP_ADD;
    r.revision = status.revision;
    strcpy(r.name, "admin");
    status = account_call(&r);
    r.operation = TU_GROUP_LOOKUP;
    strcpy(r.name, "admin");
    struct tunix_user_reply group = account_call(&r);
    r.operation = TU_USER_ADD;
    r.revision = status.revision;
    r.gid = group.gid;
    strcpy(r.name, "diskadmin");
    strcpy(r.home, "/home/diskadmin");
    strcpy(r.shell, "/bin/sh");
    status = account_call(&r);
    r.operation = TU_USER_PASSWORD;
    r.revision = status.revision;
    strcpy(r.name, "diskadmin");
    strcpy(r.new_password, "disposable-storage-phrase");
    status = account_call(&r);
    r.operation = TU_USER_LOOKUP;
    strcpy(r.name, "diskadmin");
    struct tunix_user_reply account = account_call(&r);
    fflush(stdout);
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        CHECK(!setgid(account.gid) && !setuid(account.uid));
        struct tunix_storage_service_request request = {0};
        request.operation = TU_STORAGE_BROKER_OPEN;
        request.kind = TU_STORAGE_BROKER_PROBE;
        request.device = 2;
        struct tunix_storage_service_reply reply;
        int fd = -1, scope = atoi(getenv("TUNIX_STORAGE_FD"));
        strcpy(request.password, "wrong-storage-phrase");
        CHECK(!tunix_storage_service_call(scope, &request, &reply, -1, &fd) &&
              reply.error == EACCES && fd == -1);
        explicit_bzero(request.password, sizeof(request.password));
        strcpy(request.password, "disposable-storage-phrase");
        CHECK(!tunix_storage_service_call(scope, &request, &reply, -1, &fd) && !reply.error &&
              fd >= 0);
        explicit_bzero(request.password, sizeof(request.password));
        CHECK(!close(fd));
        CHECK(grant(2, 65536) == -1 && errno == EPERM);
        _exit(0);
    }
    int result;
    CHECK(waitpid(child, &result, 0) == child && !result);
    puts("Storage administrator password authentication and wrong-password refusal passed");
}

static struct tunix_service_endpoint restart_provider(int scope,
                                                      struct tunix_service_endpoint old) {
    CHECK(!kill(old.pid, SIGKILL));
    for (unsigned i = 0; i < 300; ++i) {
        struct tunix_service_endpoint next;
        if (!tunix_service_query(scope, &next) && next.instance != old.instance && next.instance)
            return next;
        const struct timespec delay = {0, 50000000};
        nanosleep(&delay, NULL);
    }
    CHECK(0 && "provider restart timeout");
    return old;
}

static void broker_restart(void) {
    int scope = atoi(getenv("TUNIX_STORAGE_FD")), users = atoi(getenv("TUNIX_USER_FD"));
    int error;
    int data = broker(TU_STORAGE_BROKER_DATA, 2, 1, TU_STORAGE_READ, &error);
    CHECK(!error);
    const int config =
        open("/etc/storage-srv.conf", O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW, 0600);
    const char policy[] = "workers=8\n";
    char comment[1024];
    memset(comment, 'x', sizeof(comment));
    comment[0] = '#';
    comment[sizeof(comment) - 1] = '\n';
    CHECK(config >= 0);
    for (unsigned i = 0; i < 5; ++i)
        CHECK(write(config, comment, sizeof(comment)) == sizeof(comment));
    CHECK(write(config, policy, sizeof(policy) - 1) == sizeof(policy) - 1 && !close(config));
    struct tunix_service_endpoint old;
    CHECK(!tunix_service_query(scope, &old));
    struct tunix_service_endpoint current = restart_provider(scope, old);
    char bytes[20];
    CHECK(pread(data, bytes, sizeof(bytes), 0) == sizeof(bytes) &&
          !memcmp(bytes, "scoped storage data\n", 20));
    /* The mutable supervisor directory follows only init's explicit restart.
     * Connections/proofs remain bound to the old incarnation and never retarget. */
    int ready = -1;
    for (unsigned i = 0; i < 200; ++i) {
        struct tunix_storage_service_request r = {0};
        r.operation = TU_STORAGE_BROKER_OPEN;
        r.kind = TU_STORAGE_BROKER_PROBE;
        r.device = 2;
        struct tunix_storage_service_reply reply;
        if (!tunix_storage_service_call(scope, &r, &reply, -1, &ready) && !reply.error)
            break;
        const struct timespec delay = {0, 50000000};
        nanosleep(&delay, NULL);
    }
    CHECK(ready >= 0 && !close(ready));
    CHECK(!tunix_service_query(users, &old));
    restart_provider(users, old);
    /* Account replacement also retires the old delegated storage dependency. */
    for (unsigned i = 0; i < 300; ++i) {
        struct tunix_service_endpoint next;
        if (!tunix_service_query(scope, &next) && next.instance != current.instance &&
            next.instance)
            break;
        const struct timespec delay = {0, 50000000};
        nanosleep(&delay, NULL);
        CHECK(i != 299);
    }
    ready = -1;
    for (unsigned i = 0; i < 200; ++i) {
        struct tunix_storage_service_request r = {0};
        r.operation = TU_STORAGE_BROKER_OPEN;
        r.kind = TU_STORAGE_BROKER_PROBE;
        r.device = 2;
        struct tunix_storage_service_reply reply;
        if (!tunix_storage_service_call(scope, &r, &reply, -1, &ready) && !reply.error)
            break;
        const struct timespec delay = {0, 50000000};
        nanosleep(&delay, NULL);
    }
    CHECK(ready >= 0 && !close(ready));
    CHECK(pread(data, bytes, sizeof(bytes), 0) == sizeof(bytes) && !close(data));
    puts("Storage broker restarted with eight configured workers passed");
    puts("Storage broker/account replacement and issued-descriptor lifetime passed");
}

static void concurrent_conversations(void) {
    const char* scope = getenv("TUNIX_STORAGE_FD");
    CHECK(scope && atoi(scope) >= 3);
    int clients[64];
    for (unsigned i = 0; i < sizeof(clients) / sizeof(clients[0]); ++i) {
        clients[i] = tunix_service_connect(atoi(scope), "storage", SOCK_CLOEXEC);
        CHECK(clients[i] >= 0);
    }
    for (uint64_t sequence = 1; sequence <= 2; ++sequence) {
        struct tunix_storage_service_request request = {0};
        request.version = TUNIX_STORAGE_SERVICE_VERSION;
        request.size = sizeof(request);
        request.operation = TU_STORAGE_BROKER_STATUS;
        request.sequence = sequence;
        for (unsigned i = 0; i < sizeof(clients) / sizeof(clients[0]); ++i)
            CHECK(send(clients[i], &request, sizeof(request), 0) == sizeof(request));
        for (unsigned i = 0; i < sizeof(clients) / sizeof(clients[0]); ++i) {
            struct pollfd ready = {clients[i], POLLIN, 0};
            struct tunix_storage_service_reply reply;
            CHECK(poll(&ready, 1, 5000) == 1 && (ready.revents & POLLIN));
            CHECK(recv(clients[i], &reply, sizeof(reply), MSG_TRUNC) == sizeof(reply) &&
                  reply.sequence == sequence && reply.ready && !reply.error);
        }
    }
    for (unsigned i = 0; i < sizeof(clients) / sizeof(clients[0]); ++i)
        CHECK(!close(clients[i]));
    puts("Storage broker served 64 concurrent conversations passed");
}

int main(void) {
    concurrent_conversations();
    uint64_t sizes[2] = {0};
    struct tunix_hardware_query query = {0};
    query.version = TU_HARDWARE_VERSION;
    query.bytes = sizeof(query);
    query.kind = TU_HARDWARE_BLOCK;
    do {
        CHECK(!tunix_hardware_query(&query));
        for (unsigned i = 0; i < query.count; ++i) {
            const struct tunix_block_record* disk = &query.records.blocks[i];
            if (disk->identity <= 2 && disk->identity) {
                CHECK(disk->sector_bytes == 512);
                sizes[disk->identity - 1] = disk->sectors;
            }
        }
    } while (query.count);
    CHECK(sizes[0] && sizes[1] == 65536);
    int root = grant(1, sizes[0]), scratch = grant(2, sizes[1]);
    CHECK(root >= 0 && scratch >= 0);
    CHECK(fcntl(root, F_SETFD, 0) == -1 && errno == EPERM);
    int snapshot = action(TU_STORAGE_INSPECT, root);
    struct tunix_storage_info info;
    CHECK(snapshot >= 0 && read(snapshot, &info, sizeof(info)) == sizeof(info));
    CHECK(info.version == TUNIX_STORAGE_VERSION && info.count == 1 && info.format == 1);
    CHECK(lseek(snapshot, 0, SEEK_SET) == 0 && !close(snapshot));
    int reader = io(root, TU_STORAGE_READ);
    unsigned char sector[512], observed[512];
    CHECK(reader >= 0 && pread(reader, sector, sizeof(sector), 0) == sizeof(sector));
    CHECK(sector[510] == 0x55 && sector[511] == 0xaa && !close(reader));
    CHECK(io(root, TU_STORAGE_WRITE) == -1 && errno == EBUSY);
    int edit = action(TU_STORAGE_EDIT, root);
    CHECK(edit >= 0 && fsync(edit) == -1 && errno == ENOTSUP);
    CHECK(action(TU_STORAGE_COMMIT, edit) == -1 && errno == EBUSY);
    int normal = open("/home/storage-mounted", O_CREAT | O_RDWR | O_TRUNC, 0600);
    CHECK(normal >= 0 && write(normal, "live root\n", 10) == 10 && !fsync(normal) &&
          !close(normal));
    CHECK(!close(edit) && !close(root));

    edit = action(TU_STORAGE_EDIT, scratch);
    CHECK(edit >= 0 && pread(edit, sector, sizeof(sector), 0) == sizeof(sector));
    memset(sector, 0, sizeof(sector));
    sector[450] = 0x83;
    put32(sector + 454, 2048);
    put32(sector + 458, 16384);
    sector[510] = 0x55;
    sector[511] = 0xaa;
    CHECK(pwrite(edit, sector, sizeof(sector), 0) == sizeof(sector));
    CHECK(pwrite(edit, (const void*)1, sizeof(sector), 0) == -1 && errno == EFAULT);
    CHECK(pread(edit, observed, sizeof(observed), 0) == sizeof(observed) &&
          !memcmp(sector, observed, 512));
    CHECK(pwrite(edit, sector, sizeof(sector), 1 << 20) == -1 && errno == EACCES);
    reader = io(scratch, TU_STORAGE_READ);
    CHECK(reader >= 0 && pread(reader, observed, 512, 0) == 512 && !observed[510] &&
          !close(reader));
    int restricted = narrow(scratch, 0, TU_STORAGE_LAYOUT | TU_STORAGE_LAYOUT_META, 0, sizes[1], 4);
    CHECK(restricted >= 0);
    int denied = action(TU_STORAGE_EDIT, restricted);
    CHECK(denied >= 0 && pwrite(denied, sector, 512, 0) == 512);
    CHECK(action(TU_STORAGE_COMMIT, denied) == -1 && errno == EPERM);
    CHECK(!close(denied) && !close(restricted));
    int limited = dup(edit);
    CHECK(limited >= 0 && !tunix_fd_rights_limit(limited, TU_RIGHT_IOCTL | TU_RIGHT_STAT));
    CHECK(action(TU_STORAGE_COMMIT, limited) == -1 && errno == EPERM && !close(limited));
    CHECK(!action(TU_STORAGE_COMMIT, edit));
    CHECK(action(TU_STORAGE_COMMIT, edit) == -1 && errno == ESTALE && !close(edit));

    CHECK(!mkdir("/home/storage-mount", 0700));
    struct tunix_mount_request mount = {0};
    mount.version = TU_MOUNT_VERSION;
    mount.bytes = sizeof(mount);
    mount.operation = TU_MOUNT_OPEN;
    mount.handle = -1;
    mount.rights = TU_MOUNT_ATTACH;
    mount.allowed_options = TU_MOUNT_OPTIONS;
    strcpy(mount.source, "disk1p1");
    strcpy(mount.target, "/home/storage-mount");
    int old_mount = tunix_mount_control(&mount);
    CHECK(old_mount >= 0);
    int partition = narrow(
        scratch, 1, TU_STORAGE_READ | TU_STORAGE_WRITE | TU_STORAGE_PROBE | TU_STORAGE_DELEGATE, 0,
        16384, 0);
    CHECK(partition >= 0);
    int writer = io(partition, TU_STORAGE_READ | TU_STORAGE_WRITE);
    CHECK(writer >= 0);
    struct tunix_storage_geometry geometry;
    CHECK(!ioctl(writer, TUNIX_STORAGE_GEOMETRY, &geometry) && geometry.sectors == 16384);
    CHECK(write(writer, "scoped storage data\n", 20) == 20 && !fsync(writer));
    char data[32] = {0};
    CHECK(pread(writer, data, 20, 0) == 20 && !memcmp(data, "scoped storage data\n", 20));
    CHECK(pwrite(writer, data, 1, 16384ull * 512) == -1 && errno == EINVAL);
    int alias = dup(writer);
    CHECK(alias >= 0 && !close(writer));
    edit = action(TU_STORAGE_EDIT, scratch);
    CHECK(edit >= 0 && action(TU_STORAGE_COMMIT, edit) == -1 && errno == EBUSY);
    CHECK(!close(alias));
    CHECK(pread(edit, sector, 512, 0) == 512);
    sector[450] = 0x0b;
    CHECK(pwrite(edit, sector, 512, 0) == 512);
    reader = io(partition, TU_STORAGE_READ);
    CHECK(reader >= 0);
    transfer_reader(reader);
    CHECK(!action(TU_STORAGE_COMMIT, edit) && !close(edit));
    mount.operation = TU_MOUNT_ADD;
    mount.handle = old_mount;
    mount.rights = mount.allowed_options = 0;
    strcpy(mount.type, "ext2");
    CHECK(tunix_mount_control(&mount) == -1 && errno == EPERM && !close(old_mount));
    CHECK(pread(reader, observed, 1, 0) == -1 && errno == ESTALE);
    CHECK(io(partition, TU_STORAGE_READ) == -1 && errno == ESTALE);
    CHECK(!close(reader) && !close(partition));

    writer = io(scratch, TU_STORAGE_WRITE);
    CHECK(writer >= 0 && pwrite(writer, sector, 512, 0) == -1 && errno == EPERM && !close(writer));
    edit = action(TU_STORAGE_EDIT, scratch);
    CHECK(edit >= 0 && pread(edit, sector, 512, 0) == 512);
    sector[450] = 0x83;
    CHECK(pwrite(edit, sector, 512, 0) == 512 && !action(TU_STORAGE_COMMIT, edit) && !close(edit));
    CHECK(action(TU_STORAGE_REQUESTER_PROOF, scratch) == -1 && errno == EPERM);
    int view = action(TU_STORAGE_LAYOUT_VIEW, scratch);
    CHECK(view >= 0 && pread(view, observed, 512, 0) == 512);
    CHECK(!ioctl(view, TUNIX_STORAGE_GEOMETRY, &geometry) &&
          (geometry.flags & TU_STORAGE_GEOMETRY_LAYOUT));
    CHECK(pwrite(view, observed, 512, 0) == -1 && errno == EPERM);
    CHECK(action(TU_STORAGE_COMMIT, view) == -1 && errno == EPERM && !close(view));
    int error = 0;
    int granted = broker(TU_STORAGE_BROKER_PROBE, 2, 0, 0, &error);
    CHECK(!error && read(granted, &info, sizeof(info)) == sizeof(info) && info.count == 1 &&
          !close(granted));
    granted = broker(TU_STORAGE_BROKER_DATA, 2, 1, TU_STORAGE_READ, &error);
    CHECK(!error && pread(granted, data, 20, 0) == 20 &&
          !memcmp(data, "scoped storage data\n", 20));
    CHECK(pwrite(granted, data, 1, 0) == -1 && errno == EPERM);
    reject_forged_authorization(granted);
    CHECK(!close(granted));
    CHECK(broker(TU_STORAGE_BROKER_DATA, 1, 1, TU_STORAGE_WRITE, &error) == -1 && error == EBUSY);
    // A non-supervisor root client cannot enroll arbitrary broker authority.
    const char* storage_scope = getenv("TUNIX_STORAGE_FD");
    struct tunix_storage_service_request enroll = {0};
    enroll.operation = TU_STORAGE_BROKER_BOOTSTRAP;
    enroll.device = 2;
    struct tunix_storage_service_reply response;
    int result_fd = -1;
    CHECK(
        !tunix_storage_service_call(atoi(storage_scope), &enroll, &response, scratch, &result_fd));
    CHECK(response.error == EPERM && result_fd == -1);
    edit = broker(TU_STORAGE_BROKER_EDIT, 2, 0, 0, &error);
    CHECK(!error && pread(edit, sector, 512, 0) == 512);
    sector[450] = 0x0b;
    CHECK(pwrite(edit, sector, 512, 0) == 512 && !action(TU_STORAGE_COMMIT, edit) && !close(edit));
    edit = broker(TU_STORAGE_BROKER_EDIT, 2, 0, 0, &error);
    CHECK(!error && pread(edit, sector, 512, 0) == 512);
    sector[450] = 0x83;
    CHECK(pwrite(edit, sector, 512, 0) == 512 && !action(TU_STORAGE_COMMIT, edit) && !close(edit));
    puts(
        "Storage broker authorization, peer-proof refusal, busy backing and direct descriptors passed");
    administrator();
    broker_restart();
    CHECK(!close(scratch));
    puts(
        "Storage scoped descriptors, live probes, planning, exclusivity, commit and stale references passed");
    return 0;
}
