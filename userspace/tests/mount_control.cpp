// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <tunix.h>
#include <unistd.h>
#include <tunix/mount.h>
#include <tunix/mount_namespace.h>
#include <tunix/storage.h>
#include <sys/statvfs.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

namespace {
void check(bool good, const char* what) {
    if (!good) {
        dprintf(2, "mount-test: FAILED %s errno=%d\n", what, errno);
        _exit(95);
    }
}

tunix_mount_request req(unsigned op, int fd = -1) {
    tunix_mount_request request{};
    request.version = TU_MOUNT_VERSION;
    request.bytes = sizeof(request);
    request.operation = op;
    request.handle = fd;
    return request;
}

int grant(const char* boundary, const char* source = "", unsigned rights = TU_MOUNT_RIGHTS,
          unsigned allowed = TU_MOUNT_OPTIONS) {
    auto request = req(TU_MOUNT_OPEN);
    request.rights = rights;
    request.allowed_options = allowed;
    strcpy(request.target, boundary);
    strcpy(request.source, source);
    return tunix_mount_control(&request);
}

int mount(int fd, const char* source, const char* target, const char* type, unsigned options = 0) {
    auto request = req(TU_MOUNT_ADD, fd);
    strcpy(request.target, target);
    strcpy(request.source, source);
    strcpy(request.type, type);
    request.options = options;
    return tunix_mount_control(&request);
}

int unmount(int fd, const char* target) {
    auto request = req(TU_MOUNT_REMOVE, fd);
    strcpy(request.target, target);
    return tunix_mount_control(&request);
}

void command(const char* path, const char* option, bool success = true) {
    const auto child = fork();
    check(child >= 0, "tool fork");
    if (!child) {
        char* args[]{const_cast<char*>(path), const_cast<char*>(option), nullptr};
        execve(path, args, nullptr);
        _exit(127);
    }
    int status;
    check(waitpid(child, &status, 0) == child && WIFEXITED(status) &&
              ((!WEXITSTATUS(status)) == success),
          path);
}

void wide_storage_test() {
    constexpr unsigned device = 3, partition = 130;
    auto request = [](unsigned operation, int fd = -1) {
        tunix_storage_request value{};
        value.version = TUNIX_STORAGE_VERSION;
        value.size = sizeof(value);
        value.operation = operation;
        value.handle = fd;
        return value;
    };
    auto control = request(TU_STORAGE_OPEN);
    control.device = device;
    control.rights = TU_STORAGE_PROBE | TU_STORAGE_READ | TU_STORAGE_WRITE | TU_STORAGE_DELEGATE;
    control.sectors = (16u << 20) / 512;
    const int whole = tunix_storage_control(&control);
    check(whole >= 0, "wide GPT whole handle");
    control = request(TU_STORAGE_INSPECT, whole);
    int snapshot = tunix_storage_control(&control);

    struct {
        tunix_storage_info info;
        tunix_storage_partition first;
    } header;

    check(snapshot >= 0 && read(snapshot, &header, sizeof(header)) == sizeof(header) &&
              header.info.count == partition && header.first.number == 1,
          "wide GPT snapshot across record boundary");
    tunix_storage_partition row{};
    for (unsigned i = 2; i <= partition; ++i)
        check(read(snapshot, &row, sizeof(row)) == sizeof(row) && row.number == i,
              "wide GPT snapshot record");
    check(read(snapshot, &row, sizeof(row)) == 0 && !close(snapshot), "snapshot EOF");
    control = request(TU_STORAGE_NARROW, whole);
    control.device = device;
    control.partition = partition;
    control.rights = TU_STORAGE_READ | TU_STORAGE_WRITE;
    control.sectors = row.sectors;
    const int scoped = tunix_storage_control(&control);
    check(scoped >= 0, "wide GPT partition delegation");
    control = request(TU_STORAGE_IO, scoped);
    control.flags = TU_STORAGE_READ | TU_STORAGE_WRITE;
    int data = tunix_storage_control(&control);
    constexpr char marker[] = "high partition\n";
    char bytes[sizeof(marker) - 1];
    check(data >= 0 && read(data, bytes, sizeof(bytes)) == sizeof(bytes) &&
              !memcmp(bytes, marker, sizeof(bytes)) &&
              pwrite(data, bytes, sizeof(bytes), 0) == sizeof(bytes) && !fsync(data) &&
              !close(data) && !close(scoped),
          "wide GPT partition-relative read and write");
    control = request(TU_STORAGE_IO, whole);
    control.flags = TU_STORAGE_WRITE;
    data = tunix_storage_control(&control);
    check(data >= 0 && pwrite(data, bytes, sizeof(bytes), 40 * 512) == -1 && errno == EPERM,
          "wide GPT primary table write fence");
    check(pwrite(data, bytes, sizeof(bytes), (32768 - 40) * 512) == -1 && errno == EPERM,
          "wide GPT backup table write fence");
    check(!close(data) && !close(whole), "wide GPT retirement");
    puts("mount-test: wide GPT snapshot, partition I/O and metadata fence passed");
}
}

extern "C" void mount_capability_tests() {
    auto request = req(TU_MOUNT_SNAPSHOT);
    int fd = tunix_mount_control(&request);
    const int fd_flags = fd >= 0 ? fcntl(fd, F_GETFD) : -1;
    check(fd >= 0 && fd_flags == FD_CLOEXEC, "snapshot CLOEXEC");
    tunix_mount_record row;
    unsigned count = 0;
    while (read(fd, &row, sizeof(row)) == sizeof(row)) {
        check(row.namespace_id && row.attachment && row.target[0] == '/' && row.type[0],
              "snapshot row");
        ++count;
    }
    check(count >= 2 && !close(fd), "snapshot enumeration");
    fd = grant("/");
    check(fd >= 0 && fcntl(fd, F_GETFD, 0) == FD_CLOEXEC, "mount grant");
    auto narrow = req(TU_MOUNT_NARROW, fd);
    strcpy(narrow.target, "/");
    narrow.rights = TU_MOUNT_ATTACH;
    narrow.allowed_options = TU_MOUNT_RO;
    const int limited = tunix_mount_control(&narrow);
    check(limited >= 0, "attenuation");
    narrow.handle = limited;
    narrow.rights = TU_MOUNT_RIGHTS;
    check(tunix_mount_control(&narrow) == -1 && errno == EPERM, "no redelegation amplification");
    check(unmount(limited, "/") == -1 && errno == EPERM, "detach right");
    const int inspect = tunix_namespace_open(TU_NS_RIGHTS);
    narrow.handle = inspect;
    check(tunix_mount_control(&narrow) == -1 && errno == EINVAL,
          "namespace is not mount authority");
    close(inspect);
    close(limited);
    close(fd);
    for (unsigned confined = 0; confined < 2; ++confined) {
        const auto child = fork();
        check(child >= 0, "authority fork");
        if (!child) {
            if (confined)
                check(!tunix_syscall6(TU_CAP_ENTER, 0, 0, 0, 0, 0, 0), "confinement");
            else
                check(!setuid(1000), "unprivileged identity");
            check(grant("/") == -1 && errno == EPERM, "ambient mount authority denied");
            _exit(0);
        }
        int status;
        check(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status),
              "authority child");
    }
    puts("mount-test: snapshots, descriptor authority, attenuation and confinement passed");
}

extern "C" void mount_storage_tests() {
    if (access("/etc/mount-test", F_OK))
        return;
    wide_storage_test();
    mount_capability_tests();
    struct statvfs initial, root;
    check(!statvfs("/", &root), "identify the boot filesystem");
    const char* root_type = root.f_fstypename;
    check(!strcmp(root_type, "ext2") || !strcmp(root_type, "ext4"), "disk root type");
    auto on_root = [&](const char* path) {
        struct statvfs current;
        return !statvfs(path, &current) && current.f_fsid == root.f_fsid &&
               !strcmp(current.f_fstypename, root_type);
    };
    check(!statvfs("/mnt/startup", &initial) && !strcmp(initial.f_fstypename, "fat32"),
          "fstab startup mount");
    check(on_root("/mnt/noauto"), "fstab noauto");
    command("/bin/mount", "-a");
    command("/bin/mount", "-a");
    const int startup_admin = grant("/");
    check(startup_admin >= 0 && !unmount(startup_admin, "/mnt/startup"),
          "fstab startup retirement");
    close(startup_admin);

    // A valid prefix followed by malformed syntax must mount nothing. This
    // exercises the actual utility's preflight, not a duplicate parser model.
    char saved_fstab[2048];
    int config = open("/etc/fstab", O_RDWR);
    check(config >= 0, "fstab preflight setup");
    const auto saved_bytes = read(config, saved_fstab, sizeof(saved_fstab));
    check(saved_bytes > 0 && size_t(saved_bytes) < sizeof(saved_fstab), "fstab save");
    constexpr char invalid[] = "disk0p2 /mnt/startup fat32 defaults 0 0\ninvalid\n";
    check(!ftruncate(config, 0) && lseek(config, 0, SEEK_SET) == 0 &&
              write(config, invalid, sizeof(invalid) - 1) == sizeof(invalid) - 1,
          "fstab invalid suffix");
    command("/bin/mount", "-a", false);
    check(on_root("/mnt/startup"), "no partial syntax publication");
    check(!ftruncate(config, 0) && lseek(config, 0, SEEK_SET) == 0 &&
              write(config, saved_fstab, saved_bytes) == saved_bytes && !close(config),
          "fstab restore");
    check(!mkdir("/mnt/alias", 0755) && !mkdir("/mnt/fat", 0755) && !mkdir("/mnt/other", 0755),
          "targets");
    const int handle = grant("/");
    check(handle >= 0, "admin");
    // The root and the FAT partition share a device and a cache epoch.
    // The second disk is an independent instance of the fixture's root format.
    check(mount(handle, "disk0p2", "/", "fat32") == -1 && errno == EBUSY,
          "failed root-cover publication retires prepared backing");
    check(mount(handle, "disk0p2", "/mnt/fat", root_type) == -1,
          "wrong filesystem factory rolls back lease and power enrollment");
    const unsigned policy_options[] = {TU_MOUNT_NOEXEC, TU_MOUNT_NODEV};
    for (unsigned option : policy_options) {
        check(!mount(handle, "disk0p1", "/mnt/alias", root_type, option),
              "individual mount restriction");
        struct statvfs policy;
        check(!statvfs("/mnt/alias", &policy) && (policy.f_flag & (ST_NODEV | ST_NOEXEC)) == option,
              "mount flags match statvfs without swapping nodev/noexec");
        if (option == TU_MOUNT_NOEXEC) {
            const auto child = fork();
            check(child >= 0, "noexec fork");
            if (!child) {
                char name[] = "ps";
                char* arguments[]{name, nullptr};
                execve("/mnt/alias/bin/ps", arguments, nullptr);
                _exit(errno == EACCES ? 0 : 1);
            }
            int status;
            check(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status),
                  "noexec blocks actual executable admission");
        }
        check(!unmount(handle, "/mnt/alias"), "individual policy retirement");
    }
    check(!mount(handle, "tunix:disk0p1", "/mnt/alias", root_type),
          "compatible root instance reuse");
    check(!mount(handle, "disk0p2", "/mnt/fat", "fat32"), "same-disk FAT beside root");
    DIR* parent = opendir("/mnt");
    struct stat covered{}, ordinary{};
    check(parent && !stat("/mnt/alias", &covered) && !stat("/mnt/other", &ordinary),
          "sample mounted and ordinary child");
    bool saw_cover = false, saw_ordinary = false;
    while (auto* e = readdir(parent)) {
        if (!strcmp(e->d_name, "alias"))
            saw_cover = e->d_ino == covered.st_ino;
        if (!strcmp(e->d_name, "other"))
            saw_ordinary = e->d_ino == ordinary.st_ino;
    }
    check(!closedir(parent) && saw_cover && saw_ordinary, "namespace-visible dirent identities");
    check(!mkdir("/mnt/fat/nested", 0755) &&
              !mount(handle, "disk0p1", "/mnt/fat/nested", root_type, TU_MOUNT_RO),
          "nested mount on writable FAT");
    check(unmount(handle, "/mnt/fat") == -1 && errno == EBUSY,
          "FAT parent busy with nested attachment");
    check(!unmount(handle, "/mnt/fat/nested"), "FAT nested retirement");
    int file = open("/mnt/fat/persistent.txt", O_CREAT | O_RDWR | O_TRUNC, 0644);
    check(file >= 0 && write(file, "mount persistence\n", 18) == 18 && !fsync(file), "FAT write");
    check(unmount(handle, "/mnt/fat") == -1 && errno == EBUSY, "open description busy");
    check(!close(file), "file close");
    check(!chdir("/mnt/fat"), "cwd setup");
    check(unmount(handle, "/mnt/fat") == -1 && errno == EBUSY, "cwd busy");
    check(!chdir("/"), "cwd restore");
    struct statvfs stats;
    check(!statvfs("/mnt/fat", &stats) && !strcmp(stats.f_fstypename, "fat32") && stats.f_blocks &&
              stats.f_bfree < stats.f_blocks && stats.f_files == UINT64_MAX,
          "FAT statistics");
    const auto allocated_free = stats.f_bfree;
    const int old_snapshot = [&] {
        auto request = req(TU_MOUNT_SNAPSHOT);
        return tunix_mount_control(&request);
    }();
    check(old_snapshot >= 0, "retained snapshot");
    command("/bin/mount", nullptr);
    command("/bin/df", "-hT");
    check(!unmount(handle, "/mnt/fat"), "clean FAT unmount, snapshot inert");
    close(old_snapshot);
    check(!mount(handle, "disk0p2", "/mnt/fat", "fat32", TU_MOUNT_RO), "readonly reopen");
    check(!statvfs("/mnt/fat", &stats) && stats.f_bfree == allocated_free &&
              (stats.f_flag & ST_RDONLY),
          "readonly FAT scan matches maintained counters");
    check(!mount(handle, "disk0p1", "/mnt/fat/nested", root_type, TU_MOUNT_RO) &&
              !unmount(handle, "/mnt/fat/nested"),
          "nested mount on readonly FAT");
    file = open("/mnt/fat/persistent.txt", O_RDONLY);
    char buffer[32]{};
    check(file >= 0 && read(file, buffer, sizeof(buffer)) == 18 &&
              !strcmp(buffer, "mount persistence\n"),
          "reopen persistence");
    close(file);
    check(mount(handle, "disk0p2", "/mnt/other", "fat32") == -1 && errno == EROFS,
          "readonly backing cannot be silently upgraded");
    check(open("/mnt/fat/refused", O_CREAT | O_WRONLY, 0644) == -1 && errno == EROFS,
          "readonly policy");
    check(!unmount(handle, "/mnt/fat"), "readonly retirement");
    check(!mkdir("/mnt/readonly", 0755) &&
              !mount(handle, "disk1p1", "/mnt/readonly", root_type, TU_MOUNT_RO),
          "independent readonly root format factory");
    check(!statvfs("/mnt/readonly", &stats) && (stats.f_flag & ST_RDONLY) &&
              !(stats.f_flag & ST_NOSUID),
          "readonly root format honors admitted suid policy");
    check(!mount(handle, "disk0p2", "/mnt/readonly/mnt", "fat32", TU_MOUNT_RO),
          "nested readonly attachment");
    check(unmount(handle, "/mnt/readonly") == -1 && errno == EBUSY, "nested mount busy");
    check(!unmount(handle, "/mnt/readonly/mnt"), "nested child retirement");
    check(!unmount(handle, "/mnt/readonly"), "nested parent retirement");
    file = open("/mnt/alias/bin/ps", O_RDONLY);
    check(file >= 0, "mapped image open");
    void* mapping = mmap(nullptr, 4096, PROT_READ, MAP_PRIVATE, file, 0);
    check(mapping != MAP_FAILED && !close(file), "mapped file retained after close");
    check(unmount(handle, "/mnt/alias") == -1 && errno == EBUSY, "mapping busy");
    check(!munmap(mapping, 4096), "mapping release");
    // File backing retirement is asynchronous. Retry only the definite EBUSY
    // refusal, never an unknown IO outcome after a detach.
    int detached = -1;
    for (unsigned retry = 0; retry < 100; ++retry) {
        detached = unmount(handle, "/mnt/alias");
        if (!detached || errno != EBUSY)
            break;
        timespec pause{0, 1000000};
        nanosleep(&pause, nullptr);
    }
    check(!detached, "alias retirement preserves boot root");
    const auto foreign = fork();
    check(foreign >= 0, "foreign directory fixture fork");
    if (!foreign) {
        const int home = tunix_namespace_open(TU_NS_RIGHTS);
        const int private_view = tunix_namespace_clone(home, TU_NS_ISOLATE);
        check(home >= 0 && private_view >= 0 && !tunix_namespace_enter(private_view),
              "private namespace entry");
        close(private_view);
        const int admin = grant("/");
        check(admin >= 0 && !mount(admin, "disk0p2", "/mnt/other", "fat32", TU_MOUNT_RO),
              "private mount");
        const int directory = open("/mnt/other", O_RDONLY | O_DIRECTORY);
        check(directory >= 0, "retained directory");
        close(admin);
        check(!tunix_namespace_enter(home) && !close(home), "old namespace destroyed");
        const int retained_file = openat(directory, "persistent.txt", O_RDONLY);
        char saved[32]{};
        check(retained_file >= 0 && read(retained_file, saved, sizeof(saved)) == 18 &&
                  !strcmp(saved, "mount persistence\n"),
              "detached directory still supports lookup");
        close(retained_file);
        close(directory);
        _exit(0);
    }
    int status;
    check(waitpid(foreign, &status, 0) == foreign && WIFEXITED(status) && !WEXITSTATUS(status),
          "foreign directory lifetime");
    auto scope = req(TU_MOUNT_NARROW, handle);
    strcpy(scope.target, "/mnt");
    strcpy(scope.source, "disk0p2");
    scope.rights = TU_MOUNT_ATTACH | TU_MOUNT_DETACH;
    scope.allowed_options = 0;
    const int scoped = tunix_mount_control(&scope);
    check(scoped >= 0, "volume/subtree delegation");
    check(!mount(handle, "disk0p1", "/mnt/alias", root_type), "foreign-volume alias setup");
    check(unmount(scoped, "/mnt/alias") == -1 && errno == EPERM,
          "detach respects delegated volume scope");
    check(!unmount(handle, "/mnt/alias"), "foreign-volume alias retirement");
    check(mount(scoped, "disk0p1", "/mnt/other", root_type) == -1 && errno == EPERM,
          "volume scope");
    check(mount(scoped, "disk0p2", "/var", "fat32") == -1 && errno == EPERM, "target scope");
    const auto delegate = fork();
    check(delegate >= 0, "delegated child");
    if (!delegate) {
        check(!setuid(1000) && !tunix_syscall6(TU_CAP_ENTER, 0, 0, 0, 0, 0, 0),
              "delegate confinement");
        check(!mount(scoped, "disk0p2", "/mnt/other", "fat32"),
              "confined delegated restricted mount");
        _exit(0);
    }
    check(waitpid(delegate, &status, 0) == delegate && WIFEXITED(status) && !WEXITSTATUS(status),
          "explicit capability survives confinement");
    check(!statvfs("/mnt/other", &stats) && (stats.f_flag & 15) == 15, "forced additive policies");
    check(!unmount(scoped, "/mnt/other"), "delegated detach");
    close(scoped);
    check(grant("/", "PARTUUID=00000000-01") == -1 && errno == EEXIST,
          "ambiguous disk signatures rejected");
    for (unsigned generation = 0; generation < 36; ++generation) {
        check(!mount(handle, "PARTUUID=00000000-02", "/mnt/fat", "fat32", TU_MOUNT_RO),
              "repeated instance admission");
        check(!unmount(handle, "/mnt/fat"), "repeated final instance retirement");
    }
    close(handle);
    puts(
        "mount-test: shared-volume filesystems, busy refusal, readonly, scope and persistent reopen passed");
}
