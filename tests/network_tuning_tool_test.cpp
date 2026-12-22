// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#define NETWORK_TUNING_HOST_TEST
#include "userspace/tools/sysctl.cpp"
#include <assert.h>
#include <fcntl.h>
#include <string>

namespace {
unsigned opens, writes, requests;
uint64_t generation = 1;
int retained = -1;
bool fail_second;
}

extern "C" int tunix_sysctl(tunix_sysctl_request*) {
    errno = ENOSYS;
    return -1;
}

extern "C" int tunix_network_management_open(unsigned rights) {
    assert(rights == (TUNIX_NET_INSPECT | TUNIX_NET_CONFIGURE));
    ++opens;
    retained = open("/dev/null", O_RDONLY);
    return retained;
}

extern "C" int tunix_network_management(int fd, tunix_net_message* m) {
    assert(fd == retained && m->operation == TU_NET_TUNING);
    ++requests;
    auto& r = m->tuning;
    const bool scale = !strncmp(r.name, "net.scale", 9);
    if (!scale && strcmp(r.name, "net.a") && strcmp(r.name, "net.b")) {
        errno = ENOENT;
        return -1;
    }
    if (r.operation == TU_SYSCTL_WRITE) {
        assert(m->generation == generation);
        if (fail_second && writes == 1) {
            errno = EIO;
            return -1;
        }
        assert(r.value >= 1 && r.value <= 100);
        if (scale)
            assert(r.value == 80 - writes);
        ++writes;
        ++generation;
    }
    m->generation = generation;
    r.flags = TU_SYSCTL_WRITABLE;
    r.minimum = 1;
    r.maximum = 100;
    return 0;
}

int main() {
    char path[] = "/tmp/tunix-network-tuning-XXXXXX";
    const int fd = mkstemp(path);
    assert(fd >= 0);
    close(fd);
    auto exercise = [&](const char* text, bool okay, unsigned expected_writes) {
        auto* f = fopen(path, "w");
        assert(f);
        assert(fwrite(text, 1, strlen(text), f) == strlen(text));
        fclose(f);
        opens = writes = requests = 0;
        assert((load_network_file(path) == 0) == okay);
        assert(writes == expected_writes && opens <= 1);
    };
    exercise("net.a=10\nnet.b=20\n", true, 2);
    exercise("net.a=10\nnet.b=0\n", false, 0);
    exercise("net.a=10\nnet.unknown=20\n", false, 0);
    exercise("net.a=10\nnet.a=20\n", false, 0);
    exercise("net.a=10\ninvalid\n", false, 0);
    std::string large = "#" + std::string(16 * 1024, 'x') + "\n";
    for (unsigned i = 80; i; --i)
        large += "net.scale" + std::to_string(i) + "=" + std::to_string(i) + "\n";
    exercise(large.c_str(), true, 80);
    const auto duplicate = large + "net.scale80=80\n";
    exercise(duplicate.c_str(), false, 0);
    large += "net.unknown=20";
    exercise(large.c_str(), false, 0);
    fail_second = true;
    exercise("net.a=10\nnet.b=20\n", false, 1);
    unlink(path);
    puts(
        "network tuning tool: whole-file preflight, exact capability and partial-failure reporting passed");
}
