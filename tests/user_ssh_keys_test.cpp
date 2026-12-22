// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "../userspace/services/user/auth.hpp"
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

using namespace service::users;

int main() {
    char temporary[] = "/tmp/tunix-ssh-keys-XXXXXX";
    assert(mkdtemp(temporary));
    Account account{};
    strcpy(account.home, "/");
    account.uid = getuid();
    auto dir = open(temporary, O_DIRECTORY);
    assert(dir >= 0 && mkdirat(dir, ".ssh", 0700) == 0);
    auto keys = openat(dir, ".ssh", O_DIRECTORY);
    assert(keys >= 0);
    const char* digest = "9de8a23119db6492ef40542eb343c0d884c627f46fbd999bf4d9c5f884f905cd";
    auto write_keys = [&](const char* contents) {
        int fd = openat(keys, "authorized_keys", O_WRONLY | O_TRUNC | O_CREAT, 0600);
        assert(fd >= 0 && write(fd, contents, strlen(contents)) == ssize_t(strlen(contents)));
        assert(close(fd) == 0);
    };
    write_keys("# header\n ssh-ed25519\tAAAA test key");
    assert(authorized_ssh_key_at(dir, account, digest));
    assert(fchmod(keys, 0770) == 0 && !authorized_ssh_key_at(dir, account, digest));
    assert(fchmod(keys, 0700) == 0);
    write_keys("restrict ssh-ed25519 AAAA\nssh-ed25519 BBBB\n");
    assert(!authorized_ssh_key_at(dir, account, digest));
    // Slide the read boundary through both fields, the separator and the
    // line ending. A restrictive option or a comment must stay on its line.
    const std::string record = "ssh-ed25519 \t AAAA";
    for (size_t split = 0; split <= record.size() + 2; ++split) {
        const std::string pad(4096 - split, ' ');
        write_keys((pad + record + "\r\n").c_str());
        assert(authorized_ssh_key_at(dir, account, digest));
        write_keys((pad + "restrict " + record + "\nwrong blob " + record).c_str());
        assert(!authorized_ssh_key_at(dir, account, digest));
    }
    write_keys(("ssh-ed25519 " + std::string(8192, 'B') + "\n" + record).c_str());
    assert(authorized_ssh_key_at(dir, account, digest));
    write_keys("ssh-ed25519 AAAA\n");
    assert(fchmodat(keys, "authorized_keys", 0620, 0) == 0 &&
           !authorized_ssh_key_at(dir, account, digest));
    assert(renameat(keys, "authorized_keys", keys, "elsewhere") == 0);
    assert(fchmodat(keys, "elsewhere", 0600, 0) == 0);
    assert(symlinkat("elsewhere", keys, "authorized_keys") == 0 &&
           !authorized_ssh_key_at(dir, account, digest));
    assert(unlinkat(keys, "authorized_keys", 0) == 0 && unlinkat(keys, "elsewhere", 0) == 0);
    close(keys);
    assert(unlinkat(dir, ".ssh", AT_REMOVEDIR) == 0);
    close(dir);
    assert(rmdir(temporary) == 0);
    puts("PASS: OpenSSH authorized key records, permissions and symlink policy");
}
