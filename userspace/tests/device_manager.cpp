// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "../device/control.hpp"
#include <tunix/capability.h>
#include <tunix/mount_namespace.h>
#include <tunix/process_info.h>
#include <tunix/service.h>
#include <tunix/storage.h>
#include <tunix/hardware_info.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

namespace {
void check(bool ok, const char* name) {
    if (ok)
        return;
    dprintf(2, "device-check: FAIL %s errno=%d\n", name, errno);
    _exit(1);
}

void mark(const char* marker) {
    dprintf(1, "device-check: %s\n", marker);
}

void rule(const char* text) {
    int fd = open("/etc/device-rules.d/90-test.rules", O_WRONLY | O_CREAT | O_TRUNC, 0644);
    check(fd >= 0 && write(fd, text, strlen(text)) == ssize_t(strlen(text)) && !close(fd),
          "write policy");
}

const tunix_device_record* find(const tunix_device_list& list, uint64_t id) {
    for (size_t i = 0; i < list.count; ++i)
        if (list.records[i].id == id)
            return &list.records[i];
    return nullptr;
}

int member(uint64_t id) {
    char path[64];
    snprintf(path, sizeof(path), "/dev/by-id/%lu", id);
    int fd = open(path, O_RDONLY | O_NONBLOCK);
    tunix_device_record record{};
    check(fd >= 0 && !tunix_device_from_fd(fd, &record) && record.id == id, "metadata by ID");
    return fd;
}

void stale(int fd) {
    tunix_device_record record;
    pollfd item{fd, POLLIN, 0};
    check(poll(&item, 1, 0) == 1 && (item.revents & POLLHUP), "removed handle HUP");
    check(tunix_device_from_fd(fd, &record) < 0 && errno == ENODEV, "stale descriptor");
}

void directories(const tunix_device_list& list) {
    DIR* directory = opendir("/dev/by-id");
    check(directory, "device directory");
    size_t seen = 0;
    int64_t last = 0;
    for (;;) {
        errno = 0;
        const auto* row = readdir(directory);
        if (!row) {
            check(!errno && seen == list.count, "complete directory");
            break;
        }
        if (row->d_name[0] == '.')
            continue;
        check(seen < list.count, "extra directory member");
        const auto& device = list.records[seen++];
        const bool block = device.kind == TU_DEV_DISK || device.kind == TU_DEV_PARTITION;
        check(strtoull(row->d_name, nullptr, 10) == device.id &&
                  row->d_type == (block ? DT_BLK : DT_CHR) && row->d_off > last,
              "stable directory cookie and type");
        last = row->d_off;
        struct stat info;
        check(!fstatat(dirfd(directory), row->d_name, &info, 0) && info.st_ino == row->d_ino &&
                  info.st_rdev == device.id,
              "directory and lookup agree");
    }
    closedir(directory);
    char target[96]{};
    auto n = readlink("/dev/by-name/system-disk", target, sizeof(target));
    check(n > 9 && n < ssize_t(sizeof(target)) && !strncmp(target, "../by-id/", 9),
          "relative identity link");
}

void denial(int disk) {
    tunix_service_launch launch;
    check(tunix_service_start_provider(TU_ROLE_DEVICE, &launch) < 0 && errno == EPERM,
          "unsigned service launch");
    tunix_device_control apply{};
    apply.operation = TU_DEVM_APPLY;
    check(tunix::devices::request(apply) < 0 && errno == EPERM, "unsigned policy");
    apply.operation = TU_DEVM_SCAN;
    check(tunix::devices::request(apply) < 0 && errno == EPERM, "unsigned media probe");
    char byte;
    check(read(disk, &byte, 1) < 0 && errno == ENOTSUP, "no raw bytes");
    check(open("/dev/by-name/system-disk", O_RDWR) < 0 && errno == EACCES, "no raw writes");
    const auto child = fork();
    check(child >= 0, "permission fork");
    if (!child) {
        const int view = tunix_namespace_clone(TU_NS_CURRENT, TU_NS_ISOLATE);
        check(view >= 0 && !tunix_namespace_enter(view) && !close(view), "isolated mount view");
        const int local = open("/dev/by-name/system-disk", O_RDONLY);
        tunix_device_record inherited{}, current{};
        check(local >= 0 && !tunix_device_from_fd(disk, &inherited) &&
                  !tunix_device_from_fd(local, &current) && inherited.id == current.id &&
                  !close(local),
              "relative link honors copied devfs mount");
        check(!setgid(1001) && !setuid(1001), "unprivileged");
        check(open("/dev/by-name/system-disk", O_RDONLY) < 0 && errno == EACCES, "owner/mode");
        check(tunix_device_reload() < 0 && errno == EPERM, "admin reload");
        const int input = tunix_device_watch(TU_DEV_MASK(TU_DEV_INPUT), O_NONBLOCK);
        check(input >= 0 && !tunix_cap_enter(), "confinement");
        tunix_device_list list{};
        check(tunix_device_watch(0, 0) < 0 && errno == EPERM &&
                  tunix_device_snapshot(-1, &list) < 0 && errno == EPERM,
              "ambient observation");
        check(!tunix_device_snapshot(input, &list) && list.count && !list.reload,
              "confined watch rebase");
        for (size_t i = 0; i < list.count; ++i)
            check(list.records[i].kind == TU_DEV_INPUT, "confined filter");
        check(!tunix_fd_rights_limit(input, TU_RIGHT_POLL) &&
                  tunix_device_snapshot(input, &list) < 0,
              "confined rebase requires read");
        tunix_device_list_free(&list);
        tunix_device_record record{};
        check(!tunix_device_from_fd(disk, &record), "delegated handle");
        check(!tunix_fd_rights_limit(disk, TU_RIGHT_STAT) &&
                  tunix_device_from_fd(disk, &record) < 0,
              "limited descriptor");
        _exit(0);
    }
    int status;
    check(waitpid(child, &status, 0) == child && !status, "permission result");
}

void policy(tunix_device_list& list) {
    // The native journal observes reload attempts. Inotify follows only
    // visible devfs names of successfully published generations.
    const auto aliases = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    const auto wd = inotify_add_watch(aliases, "/dev/by-name", IN_CREATE | IN_DELETE);
    check(wd > 0, "devfs alias directory watch");
    auto alias_events = [&](bool applying) {
        // The fixture replaces system-disk with primary and redirects
        // ethernet to a hidden, ambiguous name. root-volume stays visible.
        unsigned seen = 0;
        while (seen != 7) {
            pollfd p{aliases, POLLIN, 0};
            check(poll(&p, 1, 1000) == 1 && (p.revents & POLLIN), "devfs alias poll");
            alignas(inotify_event) unsigned char bytes[sizeof(inotify_event) + 256];
            const auto size = read(aliases, bytes, sizeof(bytes));
            check(size > 0, "devfs alias read");
            for (size_t at = 0; at < size_t(size);) {
                auto* event = reinterpret_cast<inotify_event*>(bytes + at);
                at += sizeof(*event);
                check(at <= size_t(size) && event->wd == wd && event->len &&
                          event->len <= size_t(size) - at,
                      "devfs alias record");
                unsigned bit = !strcmp(event->name, "primary")       ? 1
                               : !strcmp(event->name, "system-disk") ? 2
                               : !strcmp(event->name, "ethernet")    ? 4
                                                                     : 0;
                check(bit && !(seen & bit) &&
                          event->mask == ((applying == (bit == 1)) ? IN_CREATE : IN_DELETE),
                      "published alias change");
                seen |= bit;
                at += event->len;
            }
        }
    };
    const auto watcher = tunix_device_watch(TU_DEV_MASK(TU_DEV_POLICY), O_NONBLOCK);
    const auto filtered = tunix_device_watch(TU_DEV_MASK(TU_DEV_PCI), O_NONBLOCK);
    check(watcher >= 0 && filtered >= 0 && fcntl(watcher, F_GETFD) & FD_CLOEXEC,
          "watch registration");
    check(!tunix_device_snapshot(filtered, &list) && list.count, "filtered snapshot");
    for (size_t i = 0; i < list.count; ++i)
        check(list.records[i].kind == TU_DEV_PCI, "filter");
    tunix_device_event event;
    check(read(watcher, &event, sizeof(event)) < 0 && errno == EAGAIN, "initial EAGAIN");
    rule("kind=disk transport=ahci alias=primary\nkind=pci alias=ambiguous\n");
    check(!tunix_device_reload(), "successful reload");
    alias_events(true);
    struct stat info;
    check(!stat("/dev/by-name/primary", &info) && S_ISBLK(info.st_mode), "alias publication");
    check(lstat("/dev/by-name/ambiguous", &info) < 0 && errno == ENOENT, "ambiguous rule");
    check(read(watcher, &event, sizeof(event) - 1) < 0 && errno == EMSGSIZE, "whole records");
    check(tunix_syscall6(TU_READ, watcher, 1, sizeof(event), 0, 0, 0) == -EFAULT,
          "bad event destination");
    check(read(watcher, &event, sizeof(event)) == sizeof(event) && event.action == TU_DEV_RELOAD,
          "fault preserved event");
    rule("kind=disk alias=broken\nkind=pci run=true\n");
    check(tunix_device_reload() < 0 && errno == EINVAL, "invalid rule refusal");
    pollfd names{aliases, POLLIN, 0};
    check(poll(&names, 1, 0) == 0, "no devfs event for failed reload");
    check(!stat("/dev/by-name/primary", &info) && lstat("/dev/by-name/broken", &info) < 0 &&
              errno == ENOENT,
          "atomic rollback");
    rule("");
    check(!tunix_device_reload(), "restore policy");
    alias_events(false);
    close(aliases);
    check(lstat("/dev/by-name/primary", &info) < 0 && errno == ENOENT, "remove old alias");
    // Leave this reader stalled through real events. An unrelated PCI watcher
    // must see neither a reload nor overflow while the old cursor is lapped.
    pollfd pending{watcher, POLLIN, 0};
    do {
        check(!tunix_device_reload(), "churn");
        check(poll(&pending, 1, 0) == 1, "poll after reload");
    } while (!(pending.revents & POLLERR));
    check(read(watcher, &event, sizeof(event)) < 0 && errno == EOVERFLOW, "monitor loss");
    check(read(watcher, &event, sizeof(event)) < 0 && errno == EOVERFLOW, "sticky overflow");
    check(read(filtered, &event, sizeof(event)) < 0 && errno == EAGAIN, "unrelated loss");
    check(!tunix_device_snapshot(watcher, &list) && list.count == 0 && !list.reload,
          "overflow recovery");
    check(!tunix_device_reload() && read(watcher, &event, sizeof(event)) == sizeof(event) &&
              event.device.sequence > list.sequence,
          "resumed cursor");
    close(watcher);
    close(filtered);
    mark("permissions, filters, overflow, failed copy and reload passed");
}

class Stream {
    int fd;
    uint64_t cursor;
    tunix_device_event batch[12];
    size_t at = 0, count = 0;

public:
    Stream() : fd(tunix_device_watch(0, O_NONBLOCK)) {
        tunix_device_list list{};
        check(fd >= 0 && !tunix_device_snapshot(fd, &list), "snapshot subscription");
        cursor = list.sequence;
        tunix_device_list_free(&list);
    }

    ~Stream() {
        close(fd);
    }

    tunix_device_record expect(unsigned kind, unsigned action) {
        for (;;) {
            if (at == count) {
                pollfd p{fd, POLLIN, 0};
                check(poll(&p, 1, 15000) == 1 && (p.revents & POLLIN), "hotplug poll");
                const auto n = read(fd, batch, sizeof(batch));
                check(n > 0 && !(size_t(n) % sizeof(*batch)), "batched read");
                at = 0;
                count = size_t(n) / sizeof(*batch);
            }
            auto& e = batch[at++];
            check(e.version == TUNIX_DEVICE_MANAGER_VERSION && e.device.sequence == cursor + 1,
                  "snapshot boundary");
            cursor = e.device.sequence;
            if (e.device.kind == kind && e.action == action)
                return e.device;
        }
    }
};

void input(Stream& events) {
    int first = -1;
    uint64_t old = 0;
    for (int pass = 0; pass < 2; ++pass) {
        mark(pass ? "replug mouse" : "plug mouse");
        const auto usb = events.expect(TU_DEV_USB, TU_DEV_ADD);
        const auto input = events.expect(TU_DEV_INPUT, TU_DEV_ADD);
        check(input.parent == usb.id && input.id > old, "USB input ancestry and identity");
        check(events.expect(TU_DEV_USB, TU_DEV_READY).id == usb.id && !tunix_device_settle(),
              "hotplug reconciled");
        const int current = member(input.id);
        if (pass) {
            stale(first);
            close(first);
            close(current);
            break;
        }
        first = current;
        old = input.id;
        mark("unplug mouse");
        check(events.expect(TU_DEV_USB, TU_DEV_REMOVING).id == usb.id, "USB retirement");
        check(events.expect(TU_DEV_INPUT, TU_DEV_REMOVE).id == old, "input withdrawal");
        check(events.expect(TU_DEV_USB, TU_DEV_REMOVE).id == usb.id, "USB withdrawal");
        stale(first);
    }
    mark("mouse retirement and replug passed");
}

// The test runner supplies a writable clone of the MBR root on one profile.
// Exercise both mutation routes on this disk only. An open metadata descriptor
// must never start describing the partition at the same slot after replacement.
void replace_volume(Stream& events, const tunix_device_record& disk, tunix_device_record& part) {
    const auto sibling = events.expect(TU_DEV_PARTITION, TU_DEV_ADD);
    check(sibling.parent == disk.id && sibling.unit == 3 && *sibling.partuuid, "sparse MBR slot");
    char path[96];
    snprintf(path, sizeof(path), "/dev/disk/by-partuuid/%s", sibling.partuuid);
    const int sibling_fd = open(path, O_RDONLY);
    auto unaffected = [&] {
        struct stat info;
        tunix_device_record current{};
        check(sibling_fd >= 0 && !tunix_device_from_fd(sibling_fd, &current) &&
                  current.id == sibling.id && current.sequence == sibling.sequence &&
                  !stat(path, &info) && info.st_rdev == sibling.id,
              "sibling endpoint and alias preserved");
    };
    unaffected();
    auto request = [](unsigned op, int fd = -1) {
        tunix_storage_request value{};
        value.version = TUNIX_STORAGE_VERSION;
        value.size = sizeof(value);
        value.operation = op;
        value.handle = fd;
        return value;
    };
    auto authority = [&](const tunix_device_record& volume) {
        auto r = request(TU_STORAGE_OPEN);
        r.device = disk.source;
        r.partition = volume.unit;
        r.sectors = volume.sectors;
        r.rights = TU_STORAGE_READ | TU_STORAGE_WRITE;
        const int fd = tunix_storage_control(&r);
        check(fd >= 0, "scoped writer handle");
        return fd;
    };
    auto writer = [&](int fd) {
        auto r = request(TU_STORAGE_IO, fd);
        r.flags = TU_STORAGE_READ | TU_STORAGE_WRITE;
        const int data = tunix_storage_control(&r);
        check(data >= 0, "scoped writer");
        return data;
    };
    const int handle = authority(part);
    const int previous = member(part.id);
    const int data = writer(handle);
    const int alias = dup(data);
    check(alias >= 0 && !close(data), "writer description");
    check(events.expect(TU_DEV_PARTITION, TU_DEV_REMOVE).id == part.id && !tunix_device_settle(),
          "volume withdrawn before write");
    stale(previous);
    close(previous);
    tunix_device_list list{};
    check(!tunix_device_snapshot(-1, &list), "during write");
    const auto* busy = find(list, disk.id);
    check(busy && (busy->flags & TU_DEV_F_BUSY) && !find(list, part.id), "raw owner visible");
    unaffected();
    tunix_device_list_free(&list);
    unsigned char byte;
    check(pread(alias, &byte, 1, 0) == 1 && pwrite(alias, &byte, 1, 0) == 1 && !fsync(alias) &&
              !close(alias),
          "raw writer retirement");
    auto fresh = events.expect(TU_DEV_PARTITION, TU_DEV_ADD);
    check(fresh.parent == disk.id && fresh.id > part.id && !strcmp(fresh.uuid, part.uuid) &&
              !tunix_device_settle(),
          "rescan on last writer close");
    unaffected();

    const int before = member(fresh.id);
    auto r = request(TU_STORAGE_OPEN);
    r.device = disk.source;
    r.sectors = disk.sectors;
    r.rights = TU_STORAGE_LAYOUT | TU_STORAGE_LAYOUT_META;
    const int owner = tunix_storage_control(&r);
    check(owner >= 0, "layout owner");
    r = request(TU_STORAGE_EDIT, owner);
    const int edit = tunix_storage_control(&r);
    uint32_t signature;
    check(edit >= 0 && pread(edit, &signature, sizeof(signature), 440) == sizeof(signature),
          "read MBR signature");
    signature ^= 1;
    check(pwrite(edit, &signature, sizeof(signature), 440) == sizeof(signature), "edit signature");
    r = request(TU_STORAGE_COMMIT, edit);
    check(!tunix_storage_control(&r) && !close(edit) && !close(owner), "layout commit");
    const auto a = events.expect(TU_DEV_PARTITION, TU_DEV_REMOVE).id;
    const auto b = events.expect(TU_DEV_PARTITION, TU_DEV_REMOVE).id;
    check((a == fresh.id && b == sibling.id) || (a == sibling.id && b == fresh.id),
          "layout retirement");
    stale(sibling_fd);
    close(sibling_fd);
    stale(before);
    close(before);
    part = events.expect(TU_DEV_PARTITION, TU_DEV_ADD);
    const auto replacement = events.expect(TU_DEV_PARTITION, TU_DEV_ADD);
    check(replacement.unit == sibling.unit && replacement.id > sibling.id &&
              strcmp(replacement.partuuid, sibling.partuuid),
          "layout also replaced sibling");
    check(part.parent == disk.id && part.revision > fresh.revision && part.id > fresh.id &&
              strcmp(part.partuuid, fresh.partuuid) && !strcmp(part.uuid, fresh.uuid) &&
              !tunix_device_settle(),
          "layout reinspection");
    r = request(TU_STORAGE_IO, handle);
    r.flags = TU_STORAGE_READ;
    check(tunix_storage_control(&r) < 0 && errno == ESTALE, "old storage authority");
    close(handle);

    // Disjoint writes can overlap. The last close must restore each pending
    // slot exactly once, without associating a label with the other slot.
    const int left = authority(part), right = authority(replacement);
    const int one = writer(left), three = writer(right);
    check(events.expect(TU_DEV_PARTITION, TU_DEV_REMOVE).id == part.id &&
              events.expect(TU_DEV_PARTITION, TU_DEV_REMOVE).id == replacement.id,
          "concurrent volume retirement");
    check(!close(one) && !close(three) && !close(left) && !close(right), "release writers");
    const auto x = events.expect(TU_DEV_PARTITION, TU_DEV_ADD);
    const auto y = events.expect(TU_DEV_PARTITION, TU_DEV_ADD);
    const auto& first = x.unit == part.unit ? x : y;
    const auto& third = x.unit == part.unit ? y : x;
    check(first.id > part.id && third.id > replacement.id &&
              !strcmp(first.partuuid, part.partuuid) && !strcmp(first.uuid, part.uuid) &&
              !strcmp(third.partuuid, replacement.partuuid) && !*third.uuid &&
              !tunix_device_settle(),
          "restore disjoint volumes");
    part = first;
    mark("raw and layout changes passed");
}

void storage(Stream& events, const tunix_device_record& volume) {
    char path[96], part[96];
    snprintf(path, sizeof(path), "/dev/disk/by-uuid/%s", volume.uuid);
    snprintf(part, sizeof(part), "/dev/disk/by-partuuid/%s", volume.partuuid);
    struct stat status;
    check(!lstat(path, &status) && S_ISLNK(status.st_mode) && !stat(part, &status),
          "volume identifiers");
    mark("plug clone");
    auto usb = events.expect(TU_DEV_USB, TU_DEV_ADD);
    auto disk = events.expect(TU_DEV_DISK, TU_DEV_ADD);
    auto partition = events.expect(TU_DEV_PARTITION, TU_DEV_ADD);
    check(disk.parent == usb.id && disk.transport == TU_DISK_USB && partition.parent == disk.id &&
              !strcmp(partition.uuid, volume.uuid) && !strcmp(partition.partuuid, volume.partuuid),
          "USB disk parent and clone");
    check(!tunix_device_settle(), "clone settlement");
    check(lstat(path, &status) < 0 && errno == ENOENT && lstat(part, &status) < 0 &&
              errno == ENOENT,
          "duplicate volume names hidden");
    if (disk.flags & TU_DEV_F_WRITABLE) {
        replace_volume(events, disk, partition);
        check(!stat(part, &status) && status.st_rdev == volume.id && lstat(path, &status) < 0 &&
                  errno == ENOENT,
              "unique PARTUUID after edit");
    }
    const int old = member(partition.id);
    mark("unplug clone");
    auto removed = events.expect(TU_DEV_PARTITION, TU_DEV_REMOVE);
    if (disk.flags & TU_DEV_F_WRITABLE) {
        const auto other = events.expect(TU_DEV_PARTITION, TU_DEV_REMOVE);
        if (removed.unit == 3)
            removed = other;
        else
            check(other.unit == 3, "sibling removal");
    }
    check(removed.id == partition.id, "partition removal");
    check(events.expect(TU_DEV_DISK, TU_DEV_REMOVE).id == disk.id, "disk removal");
    check(events.expect(TU_DEV_USB, TU_DEV_REMOVE).id == usb.id, "storage removal");
    stale(old);
    close(old);
    check(!tunix_device_settle() && !stat(path, &status) && status.st_rdev == volume.id &&
              !stat(part, &status) && status.st_rdev == volume.id,
          "alias restored");
    mark("disk removal and duplicate volumes passed");
}

tunix_process_info service(unsigned state = TU_PROCESS_LIVE) {
    struct tunix_process_query query{};
    query.version = TU_PROCESS_INFO_VERSION;
    query.bytes = sizeof(query);
    do {
        check(!tunix_process_query(&query), "process query");
        for (unsigned i = 0; i < query.count; ++i) {
            const auto& r = query.records[i];
            if (r.ppid == 1 && r.state == state && strstr(r.name, "device-srv")) {
                check(r.euid && r.egid, "unprivileged manager");
                return r;
            }
        }
    } while (query.count);
    return {};
}

void restart() {
    const auto old = service();
    const int watch = tunix_device_watch(TU_DEV_MASK(TU_DEV_POLICY), O_NONBLOCK);
    check(watch >= 0 && old.pid > 1, "find manager");
    const timespec delay{0, 10000000};
    const auto pause_service = [&] {
        check(!kill(old.pid, SIGSTOP), "pause service");
        while (service(TU_PROCESS_STOPPED).incarnation != old.incarnation)
            nanosleep(&delay, nullptr);
    };
    pause_service();

    // A signal must wake the administrator without waiting for a new device
    // event. It cannot cancel a request which the manager might already own.
    struct sigaction action{}, previous;
    action.sa_handler = [](int) {};
    check(!sigaction(SIGALRM, &action, &previous), "install alarm");
    itimerval alarm{};
    alarm.it_value.tv_usec = 50000;
    check(!setitimer(ITIMER_REAL, &alarm, nullptr) && tunix_device_reload() < 0 && errno == EINTR,
          "interrupt reload");
    check(!setitimer(ITIMER_REAL, &alarm, nullptr) && tunix_device_settle() < 0 && errno == EINTR,
          "interrupt settle");
    tunix_device_event request;
    check(!sigaction(SIGALRM, &previous, nullptr) &&
              read(watch, &request, sizeof(request)) == sizeof(request) &&
              request.action == TU_DEV_RELOAD && tunix_device_reload() < 0 && errno == EBUSY,
          "interrupted reload stays pending");
    check(!kill(old.pid, SIGCONT) && !tunix_device_settle() &&
              read(watch, &request, sizeof(request)) < 0 && errno == EAGAIN,
          "complete interrupted request once");
    pause_service();

    // Leave a reload waiting for the old provider. The replacement must
    // neither acknowledge it nor publish this invalid policy on restart.
    rule("kind=disk alias=partial\nkind=disk run=unsupported\n");
    const auto child = fork();
    check(child >= 0, "reload waiter");
    if (!child)
        _exit(tunix_device_reload() == -1 && errno == ECONNRESET ? 0 : 1);
    pollfd pending{watch, POLLIN, 0};
    check(poll(&pending, 1, 5000) == 1 &&
              read(watch, &request, sizeof(request)) == sizeof(request) &&
              request.action == TU_DEV_RELOAD,
          "reload request published");
    tunix_device_list snapshot{};
    check(!tunix_device_snapshot(watch, &snapshot) && snapshot.reload == request.device.sequence &&
              tunix_device_reload() < 0 && errno == EBUSY,
          "one outstanding reload");
    tunix_device_list_free(&snapshot);
    close(watch);
    check(!kill(old.pid, SIGKILL), "kill service");
    int status;
    check(waitpid(child, &status, 0) == child && !status, "old reload reports service loss");
    for (;;) {
        nanosleep(&delay, nullptr);
        const auto replacement = service();
        if (replacement.pid > 1 && replacement.incarnation != old.incarnation) {
            dprintf(1, "device-check: replacement pid=%d incarnation=%lu (was %d/%lu)\n",
                    replacement.pid, replacement.incarnation, old.pid, old.incarnation);
            break;
        }
    }
    struct stat info;
    check(!tunix_device_settle() && !stat("/dev/by-name/system-disk", &info) &&
              lstat("/dev/by-name/partial", &info) < 0 && errno == ENOENT,
          "keep last complete policy while replacement is restricted");
    rule("");
    check(!tunix_device_settle() && !tunix_device_reload(), "manager restart");
    mark("restart passed");
}
}

extern "C" int main() {
    check(!tunix_device_settle(), "initial settlement");
    tunix_device_list list{};
    check(!tunix_device_snapshot(-1, &list) && list.count, "snapshot");
    for (size_t i = 0; i < list.count; ++i) {
        const auto& r = list.records[i];
        check(r.id && r.sequence <= list.sequence && (!i || r.id > list.records[i - 1].id) &&
                  (r.parent == 0 || find(list, r.parent)),
              "tree invariants");
        close(member(r.id));
    }
    directories(list);
    int fd = open("/dev/by-name/system-disk", O_RDONLY);
    check(fd >= 0, "rule alias");
    denial(fd);
    close(fd);
    fd = open("/dev/by-name/root-volume", O_RDONLY);
    tunix_device_record volume{};
    check(fd >= 0 && !tunix_device_from_fd(fd, &volume) && *volume.uuid && *volume.partuuid,
          "root partition");
    close(fd);
    policy(list);
    tunix_device_list_free(&list);
    Stream events;
    input(events);
    storage(events, volume);
    restart();
    mark("all passed");
}
