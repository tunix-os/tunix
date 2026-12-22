// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <tunix/fstab.hpp>
#include <cassert>
#include <cstring>
#include <string>

int main() {
    tunix::fstab::Table table;
    char good[] =
        "# header\n UUID=abc / ext2 rw,nosuid 0 1\nLABEL=hello\\040world /mnt/a\\011b vfat ro,noauto,nofail 0 0 # tail\n";
    assert(tunix::fstab::parse(good, table) && table.count == 2);
    assert(!strcmp(table.rows[1].source, "LABEL=hello world"));
    assert(!strcmp(table.rows[1].target, "/mnt/a\tb"));
    assert(table.rows[1].flags == TU_MOUNT_RO && !table.rows[1].automatic &&
           !table.rows[1].required);
    assert(table.rows[0].pass == 1 && table.rows[0].specified == (TU_MOUNT_RO | TU_MOUNT_NOSUID));
    char journal[] = "disk0p1 / ext4 data=ordered,commit=1,fast_commit 0 1\n"
                     "disk0p2 /data ext4 nofast_commit,data=journal,commit=0 0 2\n"
                     "disk0p3 /work ext4 noatime,data=writeback,rw,fast_commit 0 0";
    assert(tunix::fstab::parse(journal, table) && table.count == 3);
    assert(table.rows[0].flags ==
           (TU_MOUNT_DATA_ORDERED | TU_MOUNT_FAST_COMMIT | (1u << TU_MOUNT_COMMIT_SHIFT)));
    assert(table.rows[0].specified == TU_MOUNT_JOURNAL_OPTIONS);
    assert(table.rows[1].flags == (TU_MOUNT_DATA_JOURNAL | TU_MOUNT_NOFAST_COMMIT |
                                   (TU_MOUNT_COMMIT_DEFAULT << TU_MOUNT_COMMIT_SHIFT)));
    assert(table.rows[2].flags == (TU_MOUNT_DATA_WRITEBACK | TU_MOUNT_FAST_COMMIT));
    const char* bad[] = {"x / ext2 rw 0",
                         "x / ext2 rw 0 0 extra",
                         "x / ext2 sync 0 0",
                         "x / ext2 rw, 0 0",
                         "x / ext2 rw,,ro 0 0",
                         "x relative ext2 rw 0 0",
                         "x / ext4 data=journal,fast_commit 0 0",
                         "x / ext4 commit=16777216 0 0",
                         "x / ext4 commit= 0 0",
                         "x / ext4 data=garbage 0 0",
                         "x / ext2 data=ordered 0 0",
                         "x / vfat nofast_commit 0 0",
                         "x / other rw 0 0",
                         "x / ext2 rw -1 0",
                         "x / ext2 rw 4294967296 0",
                         "x / ext2 rw 0 0\nx / ext2 rw 0 0",
                         "x\\000 / ext2 rw 0 0",
                         "x\\99 / ext2 rw 0 0"};
    for (const auto* text : bad) {
        char buffer[256];
        strcpy(buffer, text);
        assert(!tunix::fstab::parse(buffer, table) && table.error_line);
    }
    // Truncating at either a byte or a row boundary can hide the root or a
    // conflicting target. Check sparse pass ordering and the noauto filter too.
    std::string policy(70000, ' ');
    for (unsigned i = 0; i != 1500; ++i)
        policy += "disk1p1 /slot" + std::to_string(i) + " ext4 ro 0 " +
                  std::to_string(i % 3 ? 4294967295u : 2u) + "\n";
    policy += "disk1p2 /skip ext4 noauto 0 1\ndisk0p1 / ext4 rw 0 1\n";
    auto with_duplicate = policy + "disk1p3 /slot1 ext2 rw 0 2\n";
    assert(tunix::fstab::parse(policy.data(), table) && table.count == 1502);
    size_t previous = 0, visited = 0;
    unsigned pass = 0;
    table.check_order([&](const auto& row) {
        assert(row.pass > pass || (row.pass == pass && row.line > previous));
        previous = row.line;
        pass = row.pass;
        ++visited;
        return true;
    });
    assert(visited == 1501 && pass == UINT32_MAX);
    assert(!tunix::fstab::parse(with_duplicate.data(), table) && table.error_line == 1503);
    char empty[] = " \t # comment\n\n";
    assert(tunix::fstab::parse(empty, table) && !table.count);
}
