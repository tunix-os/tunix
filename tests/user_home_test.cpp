// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "../userspace/services/user/home.hpp"
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <sys/stat.h>
#include <sys/resource.h>
#include <unistd.h>
#include <filesystem>
#include <fstream>
#include <string>

int main() {
    namespace fs = std::filesystem;
    namespace home = service::users::home;
    char path[] = "/tmp/tunix-user-home-XXXXXX";
    assert(mkdtemp(path));
    const fs::path root(path), skel = root / "skel", target = root / "target";
    fs::create_directory(skel);
    fs::create_directory(skel / ".config");
    fs::create_directory(target);
    std::ofstream(skel / ".config" / "hello") << "initial configuration\n";
    fs::create_symlink(".config/hello", skel / "link");
    assert(!chmod(skel.c_str(), 0755) && !chmod((skel / ".config").c_str(), 0755) &&
           !chmod((skel / ".config" / "hello").c_str(), 0644));
    const int source = open(skel.c_str(), O_RDONLY | O_DIRECTORY);
    const int destination = open(target.c_str(), O_RDONLY | O_DIRECTORY);
    assert(source >= 0 && destination >= 0);
    assert(!home::populate(destination, source, getuid()));
    assert(fs::read_symlink(target / "link") == ".config/hello");
    assert(fs::file_size(target / ".config" / "hello") == 22);
    assert(!home::transfer(destination, getuid(), getuid(), getgid()));
    assert(!home::transfer(destination, getuid(), getuid(), getgid()));
    assert(!home::discard(destination, getuid()) && fs::is_empty(target));
    assert(!chmod((skel / ".config" / "hello").c_str(), 0666));
    assert(home::populate(destination, source, getuid()) == EPERM);
    assert(!home::discard(destination, getuid()));
    assert(!chmod((skel / ".config" / "hello").c_str(), 0644));
    auto deep = skel;
    auto copied = target;
    for (unsigned i = 0; i < 24; ++i) {
        deep /= "level";
        copied /= "level";
        fs::create_directory(deep);
        assert(!chmod(deep.c_str(), 0755));
    }
    for (unsigned i = 0; i < 300; ++i) {
        const auto entry = deep / std::to_string(i);
        std::ofstream(entry) << i;
        assert(!chmod(entry.c_str(), 0644));
    }
    constexpr off_t extent = 5 * 1024 * 1024;
    const int bulk = open((deep / "bulk").c_str(), O_RDWR | O_CREAT | O_EXCL, 0600);
    assert(bulk >= 0 && !ftruncate(bulk, extent) && pwrite(bulk, "Z", 1, extent - 1) == 1 &&
           !close(bulk));

    struct rlimit nofile{};
    assert(!getrlimit(RLIMIT_NOFILE, &nofile));
    const rlimit low{24, nofile.rlim_max};
    assert(!setrlimit(RLIMIT_NOFILE, &low));
    assert(home::populate(destination, source, getuid()) == EMFILE);
    assert(!setrlimit(RLIMIT_NOFILE, &nofile));
    assert(!home::discard(destination, getuid()) && fs::is_empty(target));
    assert(!home::populate(destination, source, getuid()));
    assert(!home::transfer(destination, getuid(), getuid(), getgid()));
    assert(fs::exists(copied / "299") && fs::file_size(copied / "bulk") == extent);
    std::ifstream file(copied / "bulk");
    file.seekg(extent - 1);
    assert(file.get() == 'Z');
    file.close();
    assert(!home::discard(destination, getuid()) && fs::is_empty(target));
    assert(home::populate(source, source, getuid()) == ELOOP);

    assert(!mkfifo((skel / "pipe").c_str(), 0600));
    assert(home::populate(destination, source, getuid()) == ENOTSUP);
    close(source);
    close(destination);
    fs::remove_all(root);
    puts(
        "user-home: wide and deep skeletons, streamed copy, descriptor pressure and recovery passed");
}
