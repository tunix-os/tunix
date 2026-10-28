#include <tunix.h>
#include <tunix/service.h>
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
    puts("disk-root: disk executable, devfs, recovery and persistent write passed");
    return 0;
}
