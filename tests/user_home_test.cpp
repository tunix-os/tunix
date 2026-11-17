#include "../userspace/services/user/home.hpp"
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <sys/stat.h>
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
    assert(!mkfifo((skel / "pipe").c_str(), 0600));
    assert(home::populate(destination, source, getuid()) == ENOTSUP);
    close(source);
    close(destination);
    fs::remove_all(root);
    puts("user-home: bounded skeleton, literal links, recovery and ownership passed");
}
