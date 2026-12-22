// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <tunix/internal/device_names.hpp>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

namespace {
using namespace tunix::devices;
constexpr const char* actions[]{"",         "add",    "ready", "change", "bind",  "unbind",
                                "removing", "remove", "media", "fault",  "reload"};
static_assert(sizeof(actions) / sizeof(*actions) == TU_DEV_ACTION_END);

int usage() {
    fputs("usage: devctl list [KIND] | tree | info ID|/dev/PATH | drivers\n"
          "       devctl monitor [KIND] | reload | settle\n"
          "kinds: pci usb input disk partition policy\n",
          stderr);
    return 2;
}

int error(const char* what) {
    perror(what);
    return 1;
}

unsigned kind(const char* name) {
    if (!name)
        return 0;
    for (unsigned i = 1; i < TU_DEV_KIND_END; ++i)
        if (!strcmp(name, kinds[i]))
            return i;
    return TU_DEV_KIND_END;
}

const char* state(const tunix_device_record& r) {
    if (r.flags & TU_DEV_F_REMOVING)
        return "removing";
    if (r.flags & TU_DEV_F_FAULT)
        return "fault";
    if (r.flags & TU_DEV_F_BUSY)
        return "busy";
    if (r.flags & TU_DEV_F_BOUND)
        return "bound";
    return r.flags & TU_DEV_F_READY ? "ready" : "discovered";
}

void show(const tunix_device_record& r) {
    if (r.kind == TU_DEV_POLICY) {
        puts("policy");
        return;
    }
    char name[48];
    const auto dir = canonical(r, name);
    printf("%lu %s /dev/%s%s %s", r.id, kinds[r.kind], paths[unsigned(dir)], name, state(r));
    if (r.kind == TU_DEV_USB || r.kind == TU_DEV_PCI)
        printf(" %04x:%04x class=%06x", r.vendor, r.product, r.class_code);
    if (r.kind == TU_DEV_USB)
        printf(" port=%u%s", r.unit, r.flags & TU_DEV_F_HUB ? " hub" : "");
    if (r.kind == TU_DEV_INPUT)
        printf(" %s", r.flags & TU_DEV_F_PS2 ? "ps2" : "hid");
    if (r.kind == TU_DEV_DISK || r.kind == TU_DEV_PARTITION)
        printf(" %s sectors=%lu bytes/sector=%u", transports[r.transport], r.sectors,
               r.sector_bytes);
    if (r.driver[0])
        printf(" driver=%s", r.driver);
    if (r.flags & TU_DEV_F_DIAGNOSTIC)
        printf(" diagnostic");
    putchar('\n');
}

void details(const tunix_device_record& r) {
    show(r);
    printf("parent=%lu source=%lu sequence=%lu flags=0x%x\n", r.parent, r.source, r.sequence,
           r.flags);
    if (r.kind == TU_DEV_PCI)
        printf("revision=%02x\n", r.pci_revision);
    if (r.kind == TU_DEV_INPUT && !(r.flags & TU_DEV_F_PS2))
        printf("class=%06x interface=%u\n", r.class_code, r.unit);
    if (r.sector_bytes)
        printf("layout=%lu first=%lu writable=%s\n", r.revision, r.first,
               r.flags & TU_DEV_F_WRITABLE ? "yes" : "no");
    if (r.filesystem && r.filesystem <= TU_DEV_FS_FAT32)
        printf("filesystem=%s\n", filesystems[r.filesystem]);
    if (*r.uuid)
        printf("UUID=%s\n", r.uuid);
    if (*r.partuuid)
        printf("PARTUUID=%s\n", r.partuuid);
    if (*r.candidate)
        printf("candidate=%s\n", r.candidate);
    tunix_device_rule rule;
    if (!tunix_device_settings(r.id, &rule)) {
        printf("mode=%04o uid=%u gid=%u\n", rule.mode, rule.uid, rule.gid);
        if (rule.driver[0])
            printf("driver-rule=%s\n", rule.driver);
        if (rule.alias[0])
            printf("alias-rule=%s\n", rule.alias);
    }
}

size_t index(const tunix_device_list& list, uint64_t id) {
    size_t lo = 0, hi = list.count;
    while (lo < hi) {
        const auto mid = lo + (hi - lo) / 2;
        if (list.records[mid].id == id)
            return mid;
        if (list.records[mid].id < id)
            lo = mid + 1;
        else
            hi = mid;
    }
    return list.count;
}

int tree(const tunix_device_list& list) {
    struct Link {
        size_t child, next, parent;
    };

    auto* links = static_cast<Link*>(calloc(list.count + 1, sizeof(Link)));
    if (!links)
        return error("devctl: tree");
    // Index in reverse order using one-based links. The extra row is the
    // forest root. An iterative walk handles deep hub or bridge hierarchies.
    for (size_t i = list.count; i; --i) {
        const auto parent = index(list, list.records[i - 1].parent);
        auto& link = links[i - 1];
        link.parent = parent;
        link.next = links[parent].child;
        links[parent].child = i;
    }
    size_t i = list.count, depth = 0;
    for (;;) {
        if (links[i].child) {
            i = links[i].child - 1;
            ++depth;
        } else {
            while (i != list.count && !links[i].next) {
                i = links[i].parent;
                --depth;
            }
            if (i == list.count)
                break;
            i = links[i].next - 1;
        }
        for (size_t d = 1; d < depth; ++d)
            fputs("  ", stdout);
        show(list.records[i]);
    }
    free(links);
    return 0;
}

int info(const tunix_device_list& list, const char* value) {
    char* tail = nullptr;
    errno = 0;
    const auto id = strtoull(value, &tail, 10);
    if (errno || !id || *tail || *value == '-')
        return usage();
    const auto i = index(list, id);
    if (i == list.count) {
        errno = ENODEV;
        return error("devctl: info");
    }
    details(list.records[i]);
    return 0;
}

int monitor(unsigned filter, tunix_device_list& list) {
    const int watch = tunix_device_watch(filter ? TU_DEV_MASK(filter) : 0, 0);
    if (watch < 0)
        return error("devctl: watch");
    if (tunix_device_snapshot(watch, &list))
        return error("devctl: snapshot");
    printf("devctl: monitoring from sequence %lu\n", list.sequence);
    tunix_device_event events[16];
    for (;;) {
        fflush(stdout);
        const auto count = read(watch, events, sizeof(events));
        if (count < 0 && errno == EINTR)
            continue;
        if (count < 0 && errno == EOVERFLOW) {
            if (tunix_device_snapshot(watch, &list))
                return error("devctl: resync");
            printf("devctl: overflow, resuming from snapshot %lu\n", list.sequence);
            for (size_t i = 0; i < list.count; ++i)
                show(list.records[i]);
            continue;
        }
        if (count <= 0)
            return count ? error("devctl: monitor") : 0;
        for (size_t i = 0; i < size_t(count) / sizeof(*events); ++i) {
            const auto& event = events[i];
            printf("%lu %s ", event.device.sequence, actions[event.action]);
            show(event.device);
        }
    }
}

int run(int argc, char** argv, tunix_device_list& list) {
    if (argc < 2 || argc > 3)
        return usage();
    const auto* command = argv[1];
    const auto* arg = argc == 3 ? argv[2] : nullptr;
    const bool listing = !strcmp(command, "list"), query = !strcmp(command, "info");
    const bool watching = !strcmp(command, "monitor");
    if (query && arg && !strncmp(arg, "/dev/", 5)) {
        const int fd = open(arg, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
        if (fd < 0)
            return error(arg);
        tunix_device_record record;
        if (tunix_device_from_fd(fd, &record))
            return error(arg);
        close(fd);
        details(record);
        return 0;
    }
    const auto filter = query ? 0 : kind(arg);
    if (filter == TU_DEV_KIND_END || (arg && !listing && !watching && !query) || (query && !arg))
        return usage();
    if (watching)
        return monitor(filter, list);
    if (!strcmp(command, "reload"))
        return tunix_device_reload() ? error("devctl: reload") : 0;
    if (!strcmp(command, "settle"))
        return tunix_device_settle() ? error("devctl: settle") : 0;
    if (tunix_device_snapshot(-1, &list))
        return error("devctl: snapshot");
    if (query)
        return info(list, arg);
    if (!strcmp(command, "tree"))
        return tree(list);
    if (!listing && strcmp(command, "drivers"))
        return usage();
    for (size_t i = 0; i < list.count; ++i) {
        const auto& r = list.records[i];
        if (listing) {
            if (!filter || r.kind == filter)
                show(r);
        } else if (r.candidate[0] || r.driver[0]) {
            tunix_device_rule rule{};
            const bool pending = tunix_device_settings(r.id, &rule);
            printf("%lu %04x:%02x:%02x.%x candidate=%s rule=%s bound=%s\n", r.id, r.segment, r.bus,
                   r.slot, r.function, r.candidate,
                   pending          ? "pending"
                   : rule.driver[0] ? rule.driver
                                    : "default",
                   r.driver[0] ? r.driver : "-");
        }
    }
    return 0;
}
}

extern "C" int main(int argc, char** argv) {
    tunix_device_list list{};
    const int result = run(argc, argv, list);
    tunix_device_list_free(&list);
    return result;
}
