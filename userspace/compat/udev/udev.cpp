// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "libudev.h"
#include <tunix/internal/device_names.hpp>
#include <errno.h>
#include <fcntl.h>
#include <fnmatch.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

struct udev {
    unsigned refs;
    void* data;
};

struct udev_list_entry {
    udev_list_entry* next;
    const char* key;
    const char* value;
};

struct List {
    udev_list_entry* head;
    udev_list_entry* tail;

    bool add(const char* key, const char* value = nullptr) {
        size_t first = strlen(key) + 1;
        size_t second = value ? strlen(value) + 1 : 0;
        if (first > SIZE_MAX - sizeof(udev_list_entry) ||
            second > SIZE_MAX - sizeof(udev_list_entry) - first)
            return false;
        auto* e = static_cast<udev_list_entry*>(malloc(sizeof(udev_list_entry) + first + second));
        if (!e)
            return false;
        char* chars = reinterpret_cast<char*>(e + 1);
        memcpy(chars, key, first);
        if (value)
            memcpy(chars + first, value, second);
        *e = {nullptr, chars, value ? chars + first : nullptr};
        if (tail)
            tail->next = e;
        else
            head = e;
        tail = e;
        return true;
    }

    void clear() {
        while (head) {
            auto* old = head;
            head = old->next;
            free(old);
        }
        tail = nullptr;
    }
};

struct udev_device {
    unsigned refs;
    udev* context;
    udev_device* parent;
    tunix_device_record record;
    const char *action, *subsystem, *type;
    char sysname[48], path[64], node[80];
    List properties, attributes, links;
    bool loaded, linked;
};

struct udev_enumerate {
    unsigned refs;
    udev* context;
    List matches, excludes, names, properties, attributes, reject_attributes, results;
    uint64_t parent;
    bool ready;
};

struct udev_monitor {
    unsigned refs;
    udev* context;
    List matches;
    int fd;
};

namespace {
using Record = tunix_device_record;
constexpr char prefix[] = "/sys/devices/tunix/";

template <class T> T* retain(T* p) {
    if (p)
        __atomic_add_fetch(&p->refs, 1, __ATOMIC_RELAXED);
    return p;
}

template <class T> bool last(T* p) {
    return p && !__atomic_sub_fetch(&p->refs, 1, __ATOMIC_ACQ_REL);
}

template <class T> T* create(udev* context) {
    if (!context) {
        errno = EINVAL;
        return nullptr;
    }
    auto* p = static_cast<T*>(calloc(1, sizeof(T)));
    if (p) {
        p->refs = 1;
        p->context = retain(context);
    }
    return p;
}

const char* subsystem(const Record& record) {
    if (record.kind == TU_DEV_DISK || record.kind == TU_DEV_PARTITION)
        return "block";
    return tunix::devices::kinds[record.kind];
}

const char* type(const Record& record) {
    switch (record.kind) {
    case TU_DEV_USB:
        return "usb_device";
    case TU_DEV_DISK:
        return "disk";
    case TU_DEV_PARTITION:
        return "partition";
    default:
        return nullptr;
    }
}

void identify(udev_device& d, const Record& record) {
    using namespace tunix::devices;
    d.record = record;
    d.subsystem = subsystem(record);
    d.type = type(record);
    const auto dir = canonical(record, d.sysname);
    snprintf(d.node, sizeof(d.node), "/dev/%s%s", paths[unsigned(dir)], d.sysname);
    snprintf(d.path, sizeof(d.path), "%s%lu", prefix, record.id);
}

udev_device* wrap(udev* context, const Record& record, const char* action = nullptr) {
    auto* d = create<udev_device>(context);
    if (d) {
        identify(*d, record);
        d->action = action;
    }
    return d;
}

bool pattern(const char* match, const char* value) {
    return !match || (value && !fnmatch(match, value, 0));
}

bool selected(const List& items, const char* key, const char* value = nullptr) {
    for (auto* entry = items.head; entry; entry = entry->next)
        if (pattern(entry->key, key) && pattern(entry->value, value))
            return true;
    return false;
}

const char* find(List& list, const char* key) {
    auto* entry = udev_list_entry_get_by_name(list.head, key);
    return entry ? entry->value : nullptr;
}

int filter(List* list, const char* key, const char* value = nullptr) {
    return list && key ? (list->add(key, value) ? 0 : -ENOMEM) : -EINVAL;
}

bool number(List& list, const char* key, uint64_t n) {
    char text[21];
    snprintf(text, sizeof(text), "%lu", n);
    return list.add(key, text);
}

// Build borrowed strings lazily. The common "enumerate block devnodes" path
// allocates neither sysattrs nor property rows for irrelevant objects.
bool describe(udev_device& d) {
    const auto& r = d.record;
    auto& p = d.properties;
    auto& attr = d.attributes;
    if (!p.add("SUBSYSTEM", d.subsystem) || !p.add("DEVNAME", d.node) ||
        !p.add("DEVPATH", d.path + 4) || !number(p, "TUNIX_DEVICE_ID", r.id) ||
        !number(p, "MAJOR", major(r.id)) || !number(p, "MINOR", minor(r.id)) ||
        (d.type && !p.add("DEVTYPE", d.type)) || (r.driver[0] && !p.add("DRIVER", r.driver)) ||
        (d.action && (!p.add("ACTION", d.action) || !number(p, "SEQNUM", r.sequence))))
        return false;
    if (r.kind == TU_DEV_PCI || r.kind == TU_DEV_USB) {
        char vendor[7], device[7], pair[10];
        snprintf(vendor, sizeof(vendor), "0x%04x", r.vendor);
        snprintf(device, sizeof(device), "0x%04x", r.product);
        snprintf(pair, sizeof(pair), "%04X:%04X", r.vendor, r.product);
        if (!p.add("ID_VENDOR_ID", vendor + 2) || !p.add("ID_MODEL_ID", device + 2))
            return false;
        if (r.kind == TU_DEV_PCI)
            return p.add("ID_BUS", "pci") && p.add("PCI_ID", pair) &&
                   p.add("PCI_SLOT_NAME", d.sysname) && attr.add("vendor", vendor) &&
                   attr.add("device", device);
        return p.add("ID_BUS", "usb") && attr.add("idVendor", vendor + 2) &&
               attr.add("idProduct", device + 2);
    }
    if (r.kind == TU_DEV_INPUT)
        return p.add("ID_INPUT", "1");
    if (r.kind == TU_DEV_PARTITION || r.kind == TU_DEV_DISK) {
        if (r.transport == TU_DISK_USB && !p.add("ID_BUS", "usb"))
            return false;
        if (r.kind == TU_DEV_PARTITION &&
            (!number(attr, "partition", r.unit) || !number(p, "ID_PART_ENTRY_NUMBER", r.unit)))
            return false;
        if (r.filesystem && r.filesystem <= TU_DEV_FS_FAT32 &&
            (!p.add("ID_FS_TYPE", r.filesystem == TU_DEV_FS_FAT32
                                      ? "vfat"
                                      : tunix::devices::filesystems[r.filesystem]) ||
             !p.add("ID_FS_USAGE", "filesystem")))
            return false;
        // Linux size units are 512 bytes even on a 4Kn device.
        return (!r.uuid[0] || p.add("ID_FS_UUID", r.uuid)) &&
               (!r.partuuid[0] || p.add("ID_PART_ENTRY_UUID", r.partuuid)) &&
               number(attr, "size", r.sectors * (r.sector_bytes / 512)) &&
               number(attr, "ro", !(r.flags & TU_DEV_F_WRITABLE)) &&
               number(attr, "queue/logical_block_size", r.sector_bytes);
    }
    return true;
}

bool populate(udev_device* d) {
    if (!d)
        return false;
    if (!d->loaded && !(d->loaded = describe(*d))) {
        d->properties.clear();
        d->attributes.clear();
        errno = ENOMEM;
        return false;
    }
    return true;
}

bool devlink(udev_device& d, const char* dir, const char* suffix) {
    if (!suffix[0])
        return true;
    // Resolve links in this namespace. A duplicate UUID is not a link.
    char path[sizeof(tunix_device_rule::alias) + sizeof("/dev/disk/by-partuuid/")];
    snprintf(path, sizeof(path), "/dev/%s%s", dir, suffix);
    struct stat status{};
    return stat(path, &status) || status.st_rdev != d.record.id || d.links.add(path);
}

bool id_number(const char* text, uint64_t& id) {
    if (!text || *text < '1' || *text > '9')
        return false;
    char* end;
    errno = 0;
    id = strtoull(text, &end, 10);
    return !*end && !errno;
}

bool child_of(const tunix_device_list& list, const Record& r, uint64_t parent) {
    // Parents are older than their children. Membership belongs to the same
    // snapshot, even if a simultaneous unplug has retired the live objects.
    uint64_t id = r.id;
    for (;;) {
        if (id <= parent)
            return id == parent;
        size_t lo = 0, hi = list.count;
        while (lo < hi) {
            auto mid = lo + (hi - lo) / 2;
            if (list.records[mid].id < id)
                lo = mid + 1;
            else
                hi = mid;
        }
        if (lo == list.count || list.records[lo].id != id)
            return false;
        id = list.records[lo].parent;
    }
}

bool attributes_match(udev_enumerate& e, udev_device& d) {
    bool any = !e.properties.head;
    for (auto* item = d.properties.head; item && !any; item = item->next)
        any = selected(e.properties, item->key, item->value);
    if (!any)
        return false;
    for (auto* attr = e.attributes.head; attr; attr = attr->next) {
        auto* value = find(d.attributes, attr->key);
        if (!value || !pattern(attr->value, value))
            return false;
    }
    for (auto* attr = e.reject_attributes.head; attr; attr = attr->next) {
        auto* value = find(d.attributes, attr->key);
        if (value && pattern(attr->value, value))
            return false;
    }
    return true;
}
}

udev* udev_new() {
    auto* context = static_cast<udev*>(calloc(1, sizeof(udev)));
    return udev_ref(context);
}

udev* udev_ref(udev* context) {
    return retain(context);
}

udev* udev_unref(udev* context) {
    if (last(context))
        free(context);
    return nullptr;
}

void* udev_get_userdata(udev* context) {
    return context ? context->data : nullptr;
}

void udev_set_userdata(udev* context, void* value) {
    if (context)
        context->data = value;
}

udev_list_entry* udev_list_entry_get_next(udev_list_entry* e) {
    return e ? e->next : nullptr;
}

udev_list_entry* udev_list_entry_get_by_name(udev_list_entry* e, const char* key) {
    while (key && e && strcmp(key, e->key))
        e = e->next;
    return key ? e : nullptr;
}

const char* udev_list_entry_get_name(udev_list_entry* e) {
    return e ? e->key : nullptr;
}

const char* udev_list_entry_get_value(udev_list_entry* e) {
    return e ? e->value : nullptr;
}

udev_device* udev_device_ref(udev_device* d) {
    return retain(d);
}

udev_device* udev_device_unref(udev_device* d) {
    while (last(d)) {
        auto* parent = d->parent;
        d->properties.clear();
        d->attributes.clear();
        d->links.clear();
        udev_unref(d->context);
        free(d);
        d = parent;
    }
    return nullptr;
}

udev* udev_device_get_udev(udev_device* d) {
    return d ? d->context : nullptr;
}

udev_device* udev_device_new_from_syspath(udev* u, const char* path) {
    uint64_t id;
    if (!path || strncmp(path, prefix, sizeof(prefix) - 1) ||
        !id_number(path + sizeof(prefix) - 1, id)) {
        errno = EINVAL;
        return nullptr;
    }
    Record r;
    return tunix_device_lookup(id, &r) ? nullptr : wrap(u, r);
}

udev_device* udev_device_new_from_devnum(udev* u, char code, dev_t id) {
    Record r;
    if (tunix_device_lookup(id, &r))
        return nullptr;
    if (code != (r.kind == TU_DEV_DISK || r.kind == TU_DEV_PARTITION ? 'b' : 'c')) {
        errno = ENODEV;
        return nullptr;
    }
    return wrap(u, r);
}

udev_device* udev_device_new_from_subsystem_sysname(udev* u, const char* kind, const char* name) {
    if (!kind || !name) {
        errno = EINVAL;
        return nullptr;
    }
    tunix_device_list list{};
    if (tunix_device_snapshot(-1, &list))
        return nullptr;
    udev_device* result = nullptr;
    errno = ENODEV;
    for (size_t i = 0; i < list.count; ++i) {
        const auto& r = list.records[i];
        char canonical[48];
        tunix::devices::canonical(r, canonical);
        if (!strcmp(kind, subsystem(r)) && !strcmp(canonical, name)) {
            result = wrap(u, r);
            break;
        }
    }
    tunix_device_list_free(&list);
    return result;
}

udev_device* udev_device_new_from_device_id(udev* u, const char* id) {
    if (id && (*id == 'b' || *id == 'c')) {
        unsigned maj, min;
        char trailing;
        if (sscanf(id + 1, "%u:%u%c", &maj, &min, &trailing) == 2)
            return udev_device_new_from_devnum(u, *id, makedev(maj, min));
    } else if (id && *id == '+') {
        const auto* colon = strchr(id + 1, ':');
        if (colon) {
            auto* kind = strndup(id + 1, colon - id - 1);
            if (!kind)
                return nullptr;
            auto* result = udev_device_new_from_subsystem_sysname(u, kind, colon + 1);
            free(kind);
            return result;
        }
    }
    errno = EINVAL;
    return nullptr;
}

udev_device* udev_device_get_parent(udev_device* d) {
    if (!d || !d->record.parent)
        return nullptr;
    if (!d->parent) {
        Record r;
        if (tunix_device_lookup(d->record.parent, &r))
            return nullptr;
        d->parent = wrap(d->context, r);
    }
    return d->parent;
}

udev_device* udev_device_get_parent_with_subsystem_devtype(udev_device* d, const char* kind,
                                                           const char* wanted) {
    while ((d = udev_device_get_parent(d)))
        if (kind && !strcmp(kind, d->subsystem) &&
            (!wanted || (d->type && !strcmp(wanted, d->type))))
            return d;
    return nullptr;
}

const char* udev_device_get_syspath(udev_device* d) {
    return d ? d->path : nullptr;
}

const char* udev_device_get_devpath(udev_device* d) {
    return d ? d->path + 4 : nullptr;
}

const char* udev_device_get_subsystem(udev_device* d) {
    return d ? d->subsystem : nullptr;
}

const char* udev_device_get_devtype(udev_device* d) {
    return d ? d->type : nullptr;
}

const char* udev_device_get_sysname(udev_device* d) {
    return d ? d->sysname : nullptr;
}

const char* udev_device_get_sysnum(udev_device* d) {
    if (!d)
        return nullptr;
    const char* end = d->sysname + strlen(d->sysname);
    const char* p = end;
    while (p > d->sysname && p[-1] >= '0' && p[-1] <= '9')
        --p;
    return p == end ? nullptr : p;
}

const char* udev_device_get_devnode(udev_device* d) {
    return d ? d->node : nullptr;
}

const char* udev_device_get_driver(udev_device* d) {
    return d && d->record.driver[0] ? d->record.driver : nullptr;
}

dev_t udev_device_get_devnum(udev_device* d) {
    return d ? d->record.id : 0;
}

const char* udev_device_get_action(udev_device* d) {
    return d ? d->action : nullptr;
}

unsigned long long udev_device_get_seqnum(udev_device* d) {
    return d ? d->record.sequence : 0;
}

int udev_device_get_is_initialized(udev_device* d) {
    return d && (d->record.flags & TU_DEV_F_READY);
}

udev_list_entry* udev_device_get_properties_list_entry(udev_device* d) {
    return populate(d) ? d->properties.head : nullptr;
}

udev_list_entry* udev_device_get_sysattr_list_entry(udev_device* d) {
    return populate(d) ? d->attributes.head : nullptr;
}

const char* udev_device_get_property_value(udev_device* d, const char* key) {
    return populate(d) ? find(d->properties, key) : nullptr;
}

const char* udev_device_get_sysattr_value(udev_device* d, const char* key) {
    return populate(d) ? find(d->attributes, key) : nullptr;
}

int udev_device_set_sysattr_value(udev_device*, const char*, const char*) {
    return -EROFS;
}

udev_list_entry* udev_device_get_devlinks_list_entry(udev_device* d) {
    if (!d)
        return nullptr;
    if (!d->linked) {
        const auto& r = d->record;
        tunix_device_rule rule{};
        if (tunix_device_settings(r.id, &rule))
            return nullptr;
        if (!devlink(*d, "disk/by-uuid/", r.uuid) ||
            !devlink(*d, "disk/by-partuuid/", r.partuuid) || !devlink(*d, "by-name/", rule.alias)) {
            d->links.clear();
            return nullptr;
        }
        d->linked = true;
    }
    return d->links.head;
}

udev_enumerate* udev_enumerate_new(udev* u) {
    return create<udev_enumerate>(u);
}

udev_enumerate* udev_enumerate_ref(udev_enumerate* e) {
    return retain(e);
}

udev_enumerate* udev_enumerate_unref(udev_enumerate* e) {
    if (last(e)) {
        e->matches.clear();
        e->excludes.clear();
        e->names.clear();
        e->properties.clear();
        e->attributes.clear();
        e->reject_attributes.clear();
        e->results.clear();
        udev_unref(e->context);
        free(e);
    }
    return nullptr;
}

udev* udev_enumerate_get_udev(udev_enumerate* e) {
    return e ? e->context : nullptr;
}

int udev_enumerate_add_match_subsystem(udev_enumerate* e, const char* name) {
    return filter(e ? &e->matches : nullptr, name);
}

int udev_enumerate_add_nomatch_subsystem(udev_enumerate* e, const char* name) {
    return filter(e ? &e->excludes : nullptr, name);
}

int udev_enumerate_add_match_sysname(udev_enumerate* e, const char* name) {
    return filter(e ? &e->names : nullptr, name);
}

int udev_enumerate_add_match_property(udev_enumerate* e, const char* name, const char* value) {
    return filter(e ? &e->properties : nullptr, name, value);
}

int udev_enumerate_add_match_sysattr(udev_enumerate* e, const char* name, const char* value) {
    return filter(e ? &e->attributes : nullptr, name, value);
}

int udev_enumerate_add_nomatch_sysattr(udev_enumerate* e, const char* name, const char* value) {
    return filter(e ? &e->reject_attributes : nullptr, name, value);
}

int udev_enumerate_add_match_parent(udev_enumerate* e, udev_device* d) {
    if (!e || !d)
        return -EINVAL;
    e->parent = d->record.id;
    return 0;
}

int udev_enumerate_add_match_is_initialized(udev_enumerate* e) {
    if (!e)
        return -EINVAL;
    e->ready = true;
    return 0;
}

int udev_enumerate_scan_devices(udev_enumerate* e) {
    if (!e)
        return -EINVAL;
    tunix_device_list list{};
    int error = 0;
    List next{};
    if (tunix_device_snapshot(-1, &list)) {
        error = errno;
    } else {
        for (size_t i = 0; i < list.count; ++i) {
            const auto& r = list.records[i];
            if ((e->ready && !(r.flags & TU_DEV_F_READY)) ||
                (e->matches.head && !selected(e->matches, subsystem(r))) ||
                selected(e->excludes, subsystem(r)) || (e->parent && !child_of(list, r, e->parent)))
                continue;
            udev_device d{};
            identify(d, r);
            if (e->names.head && !selected(e->names, d.sysname))
                continue;
            if (e->attributes.head || e->reject_attributes.head || e->properties.head) {
                bool populated = populate(&d);
                bool matches = populated && attributes_match(*e, d);
                d.properties.clear();
                d.attributes.clear();
                if (!populated) {
                    error = ENOMEM;
                    break;
                }
                if (!matches)
                    continue;
            }
            if (!next.add(d.path)) {
                error = ENOMEM;
                break;
            }
        }
    }
    tunix_device_list_free(&list);
    if (error) {
        next.clear();
        return -error;
    }
    e->results.clear();
    e->results = next;
    return 0;
}

udev_list_entry* udev_enumerate_get_list_entry(udev_enumerate* e) {
    return e ? e->results.head : nullptr;
}

udev_monitor* udev_monitor_new_from_netlink(udev* u, const char* name) {
    if (!name || (strcmp(name, "udev") && strcmp(name, "kernel"))) {
        errno = EINVAL;
        return nullptr;
    }
    auto* m = create<udev_monitor>(u);
    if (!m)
        return nullptr;
    m->fd = tunix_device_watch(TU_DEV_MASK(TU_DEV_POLICY) - 1, O_NONBLOCK);
    if (m->fd < 0)
        return udev_monitor_unref(m);
    return m;
}

udev_monitor* udev_monitor_ref(udev_monitor* m) {
    return retain(m);
}

udev_monitor* udev_monitor_unref(udev_monitor* m) {
    if (last(m)) {
        if (m->fd >= 0)
            close(m->fd);
        m->matches.clear();
        udev_unref(m->context);
        free(m);
    }
    return nullptr;
}

udev* udev_monitor_get_udev(udev_monitor* m) {
    return m ? m->context : nullptr;
}

int udev_monitor_enable_receiving(udev_monitor* m) {
    return m ? 0 : -EINVAL;
}

int udev_monitor_get_fd(udev_monitor* m) {
    return m ? m->fd : -EINVAL;
}

int udev_monitor_filter_add_match_subsystem_devtype(udev_monitor* m, const char* kind,
                                                    const char* wanted) {
    return filter(m ? &m->matches : nullptr, kind, wanted);
}

int udev_monitor_filter_remove(udev_monitor* m) {
    if (!m)
        return -EINVAL;
    m->matches.clear();
    return 0;
}

int udev_monitor_filter_update(udev_monitor* m) {
    return m ? 0 : -EINVAL;
}

udev_device* udev_monitor_receive_device(udev_monitor* m) {
    if (!m) {
        errno = EINVAL;
        return nullptr;
    }
    for (;;) {
        tunix_device_event event;
        ssize_t len = read(m->fd, &event, sizeof(event));
        if (len < 0 && errno == EINTR)
            continue;
        if (len < 0 && errno == EOVERFLOW) {
            // Move the cursor first so a fresh caller enumeration cannot
            // miss an insertion between its snapshot and the next read.
            tunix_device_list list{};
            int error = tunix_device_snapshot(m->fd, &list) ? errno : ENOBUFS;
            tunix_device_list_free(&list);
            errno = error;
            return nullptr;
        }
        if (len < 0)
            return nullptr;
        if (len != sizeof(event) || event.version != TUNIX_DEVICE_MANAGER_VERSION) {
            errno = EPROTO;
            return nullptr;
        }
        const auto& r = event.device;
        if (m->matches.head && !selected(m->matches, subsystem(r), type(r)))
            continue;
        const char* action = event.action == TU_DEV_ADD      ? "add"
                             : event.action == TU_DEV_REMOVE ? "remove"
                             : event.action == TU_DEV_BIND   ? "bind"
                             : event.action == TU_DEV_UNBIND ? "unbind"
                                                             : "change";
        return wrap(m->context, r, action);
    }
}
