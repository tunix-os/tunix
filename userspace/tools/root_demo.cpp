#include <tunix.h>
#include <tunix/service.h>
#include <tunix/hardware_info.h>
#include <stdio.h>
#include <string.h>

int main() {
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
    struct tunix_hardware_query disks{};
    disks.version = TU_HARDWARE_VERSION;
    disks.bytes = sizeof(disks);
    disks.kind = TU_HARDWARE_BLOCK;
    if (tunix_hardware_query(&disks) || !disks.count || disks.total < disks.count ||
        disks.records.blocks[0].identity != 1 || !disks.records.blocks[0].sectors ||
        disks.records.blocks[0].sector_bytes != 512)
        return 7;
    struct tunix_hardware_query media{};
    media.version = TU_HARDWARE_VERSION;
    media.bytes = sizeof(media);
    media.kind = TU_HARDWARE_BLOCK_MEDIA;
    if (tunix_hardware_query(&media) || !media.count ||
        !(media.records.media[0].flags & TU_MEDIA_CATALOG_KNOWN))
        return 10;
    struct tunix_hardware_query parts{};
    parts.version = TU_HARDWARE_VERSION;
    parts.bytes = sizeof(parts);
    parts.kind = TU_HARDWARE_PARTITION;
    parts.generation = media.generation;
    if (tunix_hardware_query(&parts) || !parts.count)
        return 11;
    const auto& partition = parts.records.partitions[0];
    if (partition.disk != 1 || partition.number != 1 || partition.filesystem != TU_FS_EXT2 ||
        !(partition.flags & TU_PART_BOOT_ROOT) || !(partition.flags & TU_PART_MOUNTED) ||
        partition.mount_device != root.st_dev)
        return 12;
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
