// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/device_catalog.hpp>
#include <kernel/device_names.hpp>
#include "../userspace/services/device/rules.hpp"
#include <algorithm>
#include <cassert>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <random>
#include <vector>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

using namespace kernel::devtree;
namespace fs = std::filesystem;
using device_policy::Rules;

static_assert(sizeof(tunix_device_record) == 296);
static_assert(sizeof(tunix_device_event) == 304);
static_assert(sizeof(tunix_device_rule) == 344);

// Model root-owned fixture files without requiring host root privileges.
extern "C" int __real_fstat(int, struct stat*);

extern "C" int __wrap_fstat(int fd, struct stat* p) {
    int result = __real_fstat(fd, p);
    if (!result && p->st_uid == getuid())
        p->st_uid = 0;
    return result;
}

namespace {
void events() {
    Catalog catalog;
    Catalog::Slot first[2], extra[2];
    first[0].next = &first[1];
    extra[0].next = &extra[1];
    catalog.extend(first, first + 1);
    const auto cursor = catalog.sequence();
    tunix_device_record pci{}, usb{};
    pci.kind = TU_DEV_PCI;
    usb.kind = TU_DEV_USB;
    Entry parent{}, child{};
    usb.parent = 123;
    assert(!catalog.insert(child, usb));
    usb.parent = catalog.insert(parent, pci);
    assert(usb.parent && !catalog.insert(parent, pci));
    auto initial = catalog.insert(child, usb);
    assert(initial && initial != usb.parent);
    const auto after_add = catalog.sequence();
    catalog.remove(child);
    tunix_device_event event{};
    assert(catalog.next(cursor, 0, &event) == -TU_EOVERFLOW);
    assert(catalog.next(cursor, TU_DEV_MASK(TU_DEV_USB), &event) == 1);
    assert(event.device.id == initial && event.action == TU_DEV_ADD);
    assert(catalog.next(after_add, 0, &event) == 1);
    assert(event.device.id == initial && event.action == TU_DEV_REMOVE);
    catalog.extend(extra, extra + 1);
    const auto replacement = catalog.insert(child, usb);
    assert(replacement > initial && !catalog.find(initial));
    assert(catalog.find(replacement) == &child);
    const auto ticket = catalog.reload();
    assert(catalog.next(after_add, TU_DEV_MASK(TU_DEV_POLICY), &event) == 1);
    assert(event.action == TU_DEV_RELOAD && event.device.sequence == ticket);
    assert(catalog.next(ticket, 0, &event) == 0);
    assert(catalog.next(cursor, 0, &event) == -TU_EOVERFLOW);
    for (unsigned i = 0; i < 100000; ++i)
        catalog.notify(child, TU_DEV_CHANGE);
    assert(catalog.next(ticket, TU_DEV_MASK(TU_DEV_PCI), &event) == 0);
    assert(catalog.next(ticket, TU_DEV_MASK(TU_DEV_USB), &event) == -TU_EOVERFLOW);
    auto recent = catalog.sequence() - 4;
    for (unsigned i = 0; i < 4; ++i) {
        assert(catalog.next(recent, 0, &event) == 1);
        assert(event.device.sequence == ++recent);
    }
    catalog.forget();
    assert(catalog.next(recent, 0, &event) == 0);
    catalog.remove(child);
    catalog.remove(parent);
    assert(!catalog.count());
}

void growth() {
    Catalog catalog;
    std::vector<Entry> entries(13737);
    std::vector<Row> rows(entries.size());
    std::vector<Name> names;
    for (size_t i = 0; i < entries.size(); ++i) {
        tunix_device_record device{};
        device.kind = TU_DEV_DISK;
        device.source = i + 1;
        auto& row = rows[i];
        row.rule.id = catalog.insert(entries[i], device);
        if (i % 3 == 0)
            strcpy(row.rule.alias, "cloned");
        assert(row.prepare(entries[i].record));
        row.each_name([&](Directory dir, const char* text) { names.push_back({&row, dir, text}); });
    }
    assert(catalog.count() == entries.size());
    assert(names.size() == entries.size() * 2 + (entries.size() + 2) / 3);
    std::mt19937 random(0xd00d);
    std::shuffle(names.begin(), names.end(), random);
    Name::sort(names.data(), names.size());
    assert(std::is_sorted(names.begin(), names.end(),
                          [](const Name& a, const Name& b) { return a.before(b); }));
    uint64_t cursor = 0;
    for (size_t i = 0; i < entries.size(); ++i) {
        assert(catalog.after(cursor) == &entries[i]);
        cursor = entries[i].record.id;
        assert(bool(rows[i].hidden) == (i % 3 == 0));
        assert(rows[i].name(Directory::root)[0]);
        catalog.remove(entries[i]);
    }
    assert(!catalog.after(cursor));
}

void rules(const fs::path& root) {
    fs::remove_all(root);
    const auto base = root / "usr/lib/tunix/device-rules.d";
    const auto local = root / "etc/device-rules.d";
    fs::create_directories(base);
    fs::create_directories(local);
    int fd = open(root.c_str(), O_RDONLY | O_DIRECTORY);
    assert(fd >= 0);
    Rules policy;
    assert(policy.load(fd));
    std::ofstream(base / "10-package.rules")
        << "kind=pci class=02 mode=0400 uid=456\n"
        << "kind=input parent_kind=usb parent_vendor=1234 alias=keys\n";
    std::ofstream(base / "20-driver.rules") << "invalid shadowed file\n";
    std::ofstream(local / "20-driver.rules") << "kind=pci vendor=8086 product=10d3 "
                                                "candidate=e1000e-drv driver=local-drv gid=12\n";
    std::ofstream(base / "30-site.rules") << "kind=pci mode=0440 # last field wins\n";
    std::ofstream(local / "40-backup.rules")
        << "kind=partition transport=usb uuid=ABCD-1234 partuuid=112233AB-01 alias=backup\n"
        << "kind=partition uuid=12345678-1234-4567-89ab-123456789ABC alias=home\n";
    assert(policy.load(fd));
    tunix_device_record records[3]{};
    records[0].kind = TU_DEV_PCI;
    records[0].id = 2;
    records[0].class_code = 0x020001;
    records[0].vendor = 0x8086;
    records[0].product = 0x10d3;
    strcpy(records[0].candidate, "e1000e-drv");
    records[1].kind = TU_DEV_USB;
    records[1].id = 5;
    records[1].vendor = 0x1234;
    records[2].kind = TU_DEV_INPUT;
    records[2].id = 500;
    records[2].parent = records[1].id;
    tunix_device_list list{records, 3, 3, 506, 0};
    const auto previous = policy.evaluate(list, records[0]);
    assert(previous.mode == 0440 && previous.uid == 456 && previous.gid == 12);
    assert(!strcmp(previous.driver, "local-drv"));
    assert(!strcmp(policy.evaluate(list, records[2]).alias, "keys"));
    tunix_device_record volume{};
    volume.kind = TU_DEV_PARTITION;
    volume.transport = TU_DISK_USB;
    strcpy(volume.uuid, "abcd-1234");
    assert(!policy.evaluate(list, volume).alias[0]);
    strcpy(volume.partuuid, "112233ab-01");
    assert(!strcmp(policy.evaluate(list, volume).alias, "backup"));
    strcpy(volume.uuid, "12345678-1234-4567-89ab-123456789abc");
    assert(!strcmp(policy.evaluate(list, volume).alias, "home"));
    const auto bad = local / "50-bad.rules";
    for (auto text :
         {"kind=usb mode=0600", "kind=pci gid=4294967295", "kind=pci uid=-1",
          "kind=pci driver=/evil-drv", "kind=pci driver=x.drv", "kind=pci alias=.",
          "kind=pci mode=0400 mode=0444", "kind=usb driver=off", "kind=usb run=foo",
          "kind=usb alias=../foo", "alias=bar", "kind=input class=123 uid=1",
          "kind=partition partuuid=z0000000-01 uid=12", "kind=partition uuid=abcd uid=12",
          "kind=disk uuid=ABCD-1234 uid=11", "kind=partition uuid=0123.4567 mode=0"}) {
        std::ofstream(bad) << text;
        assert(!policy.load(fd));
        const auto kept = policy.evaluate(list, records[0]);
        assert(!memcmp(&kept, &previous, sizeof(previous)));
    }
    std::ofstream(bad) << "kind=pci alias=trusted\n";
    assert(!chmod(bad.c_str(), 0664) && !policy.load(fd));
    fs::remove(bad);
    fs::create_symlink(base / "10-package.rules", bad);
    assert(!policy.load(fd));
    fs::remove(bad);
    std::ofstream(local / "10-package.rules");
    assert(policy.load(fd));
    assert(!policy.evaluate(list, records[2]).alias[0]);
    assert(!chmod(local.c_str(), 0777) && !policy.load(fd));
    close(fd);
    fs::remove_all(root);
}
}

int main(int argc, char** argv) {
    assert(argc == 2);
    umask(0022);
    events();
    growth();
    rules(fs::path(argv[1]) / "device-rules-fixture");
    puts(
        "device catalog: filtered overflow, reuse, growth, collisions and transactional policy passed");
}
