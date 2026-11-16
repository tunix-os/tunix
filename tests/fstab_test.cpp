#include <tunix/fstab.hpp>
#include <cassert>
#include <cstring>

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
    const char* bad[] = {"x / ext2 rw 0",
                         "x / ext2 rw 0 0 extra",
                         "x / ext2 sync 0 0",
                         "x / ext2 rw, 0 0",
                         "x / ext2 rw,,ro 0 0",
                         "x relative ext2 rw 0 0",
                         "x / ext4 rw 0 0",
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
    char empty[] = " \t # comment\n\n";
    assert(tunix::fstab::parse(empty, table) && !table.count);
}
