// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <tunix.h>
#include <tunix/service.h>
#include <tunix/hardware_info.h>
#include <stdio.h>
#include <string.h>

extern "C" void mount_storage_tests();

// Minimal shell fixtures do not install coreutils. Exercise syncfs on the
// actual marker's mount before deliberately cutting power in the VM.
int main(int argc, char** argv) {
    if (argc == 3 && !strcmp(argv[1], "--sync")) {
        const int fd = open(argv[2], O_RDONLY);
        if (fd < 0)
            return 1;
        const int result = syncfs(fd);
        return close(fd) || result;
    }

    mount_storage_tests();
    if (tunix_service_role() != TU_ROLE_NONE)
        return 1;
    struct stat root, dev;
    if (stat("/", &root) || stat("/dev/null", &dev) || root.st_dev == dev.st_dev)
        return 2;
    int fd = open("/var/persist", O_CREAT | O_RDWR | O_APPEND, 0644);
    if (fd < 0)
        return 3;
    constexpr char line[] = "disk root persistence\n";
    if (write(fd, line, sizeof(line) - 1) != sizeof(line) - 1 || fsync(fd) || close(fd))
        return 4;
    int directory = open("/var", O_RDONLY | O_DIRECTORY);
    if (directory < 0 || fsync(directory) || close(directory))
        return 5;
    fd = open("/recovery/bin/init", O_RDONLY);
    if (fd < 0 || close(fd))
        return 6;
    // Observe the mounted medium without opening a raw disk or probing its
    // partition table. The native query remains valid under write ownership.
    struct tunix_hardware_query parts{};
    parts.version = TU_HARDWARE_VERSION;
    parts.bytes = sizeof(parts);
    parts.kind = TU_HARDWARE_PARTITION;
    uint64_t disk_identity = 0;
    do {
        if (tunix_hardware_query(&parts) || parts.count > TU_HARDWARE_BATCH)
            return 11;
        for (unsigned i = 0; i < parts.count; ++i) {
            const auto& partition = parts.records.partitions[i];
            if (!(partition.flags & TU_PART_BOOT_ROOT) || partition.mount_device != root.st_dev)
                continue;
            if (disk_identity || !partition.disk || !partition.number ||
                (partition.filesystem != TU_FS_EXT2 && partition.filesystem != TU_FS_EXT4) ||
                !(partition.flags & TU_PART_MOUNTED))
                return 12;
            disk_identity = partition.disk;
        }
    } while (parts.count);
    if (!disk_identity)
        return 12;
    // Match by published identity and the root's st_dev, never registry order.
    // A mixed AHCI/NVMe boot may register the unused peer before the root disk.
    struct tunix_hardware_query media{};
    media.version = TU_HARDWARE_VERSION;
    media.bytes = sizeof(media);
    media.kind = TU_HARDWARE_BLOCK_MEDIA;
    media.generation = parts.generation;
    bool known = false;
    do {
        if (tunix_hardware_query(&media) || media.count > TU_HARDWARE_BATCH)
            return 10;
        for (unsigned i = 0; i < media.count; ++i)
            if (media.records.media[i].identity == disk_identity)
                known = media.records.media[i].flags & TU_MEDIA_CATALOG_KNOWN;
    } while (media.count);
    if (!known)
        return 10;
    struct tunix_hardware_query disks{};
    disks.version = TU_HARDWARE_VERSION;
    disks.bytes = sizeof(disks);
    disks.kind = TU_HARDWARE_BLOCK;
    bool found = false;
    do {
        if (tunix_hardware_query(&disks) || disks.count > TU_HARDWARE_BATCH)
            return 7;
        for (unsigned i = 0; i < disks.count; ++i) {
            const auto& disk = disks.records.blocks[i];
            if (disk.identity == disk_identity)
                found = disk.sectors && disk.sector_bytes >= 512 && disk.sector_bytes <= 4096 &&
                        !(disk.sector_bytes & (disk.sector_bytes - 1));
        }
    } while (disks.count);
    if (!found)
        return 7;
    const auto child = fork();
    if (child < 0)
        return 8;
    if (!child) {
        char* args[]{const_cast<char*>("lsblk"), const_cast<char*>("--json"), nullptr};
        execve("/bin/lsblk", args, nullptr);
        _exit(127);
    }
    int status;
    if (waitpid(child, &status, 0) != child || !WIFEXITED(status) || WEXITSTATUS(status))
        return 9;
    puts("disk-root: mounted block observation passed");
    puts("disk-root: disk executable, devfs, recovery and persistent write passed");
    return 0;
}
