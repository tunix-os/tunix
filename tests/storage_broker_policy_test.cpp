// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "../userspace/services/storage/policy.hpp"
#include "../userspace/services/storage/protocol.hpp"
#include "../userspace/services/storage/sources.hpp"
#include <cassert>
#include <cerrno>
#include <cstring>
#include <cstdio>
#include <initializer_list>
#include <fcntl.h>
using namespace service::storage;

int main() {
    int descriptors[40];
    {
        Sources sources;
        for (size_t i = 0; i < 40; ++i) {
            descriptors[i] = open("/dev/null", O_RDONLY);
            assert(descriptors[i] >= 0 && !sources.add({100 - i, descriptors[i]}));
        }
        uint64_t next = 61;
        for (const auto& source : sources) {
            assert(source.device == next++ && source.handle == descriptors[100 - source.device]);
        }
        assert(!sources.find(60) && sources.find(99)->handle == descriptors[1]);
        const int unclaimed = open("/dev/null", O_RDONLY);
        assert(unclaimed >= 0 && sources.add({99, unclaimed}) == EEXIST && !close(unclaimed));
    }
    for (int fd : descriptors)
        assert(fcntl(fd, F_GETFD) < 0 && errno == EBADF);
    Policy policy;
    const char text[] = "# startup policy\nworkers=4\nroot_rights=47\nadmin_rights=6\n";
    assert(!policy.parse(text, sizeof(text) - 1) && policy.workers == 4);
    assert(policy.permits(0, TU_STORAGE_LAYOUT | TU_STORAGE_LAYOUT_META));
    assert(policy.permits(1000, TU_STORAGE_READ | TU_STORAGE_WRITE));
    assert(!policy.permits(1000, TU_STORAGE_LAYOUT) && !policy.permits(0, TU_STORAGE_DELEGATE));
    Policy larger;
    const char workers[] = "workers=128\n";
    assert(!larger.parse(workers, sizeof(workers) - 1) && larger.workers == 128);
    for (const char* invalid :
         {"workers=0", "workers=2\nworkers=3", "admin_rights=62", "root_rights=64",
          "root_rights=16", "unknown=2", "workers=1x", "workers=", "workers=9999999999999"}) {
        assert(policy.parse(invalid, strlen(invalid)) == EINVAL);
        assert(policy.workers == 4 && policy.admin_rights == 6); // Failed parse publishes nothing.
    }
    for (const char* valid : {"removable=0", "removable=1", "removable=2"})
        assert(!policy.parse(valid, strlen(valid)) &&
               policy.removable == unsigned(valid[10] - '0'));
    for (const char* invalid : {"removable=3", "removable=1\nremovable=0", "removable="})
        assert(policy.parse(invalid, strlen(invalid)) == EINVAL && policy.removable == 2);
    tunix_storage_service_request request{};
    request.version = TUNIX_STORAGE_SERVICE_VERSION;
    request.size = sizeof(request);
    request.sequence = 1;
    request.operation = TU_STORAGE_BROKER_OPEN;
    request.kind = TU_STORAGE_BROKER_MEDIA;
    request.device = 33;
    assert(!valid(request, 1, 0));
    request.first = 55;
    assert(valid(request, 1, 0));
    request.access = TU_STORAGE_READ;
    assert(!valid(request, 1, 0));
    request.first = 0;
    assert(valid(request, 1, 0));
    request.access |= TU_STORAGE_WRITE;
    assert(valid(request, 1, 0) && !valid(request, 1, 1));
    request.access = TU_STORAGE_WRITE;
    assert(!valid(request, 1, 0));
    request.kind = TU_STORAGE_BROKER_DATA;
    request.device = 1;
    request.access = TU_STORAGE_READ;
    assert(valid(request, 1, 0) && !valid(request, 2, 0) && !valid(request, 0, 0) &&
           !valid(request, 1, 1));
    request.partition = 130;
    assert(valid(request, 1, 0));
    request.partition = 0;
    request.slots[0] = 1;
    assert(!valid(request, 1, 0));
    request.slots[0] = 0;
    request.password[2] = 'x';
    assert(!valid(request, 1, 0));
    request.password[2] = 0;
    request.kind = TU_STORAGE_BROKER_EDIT;
    request.access = 0;
    request.slots[0] = 1;
    assert(valid(request, 1, 0));
    request.partition = 1;
    assert(!valid(request, 1, 0));
    request.kind = TU_STORAGE_BROKER_UUID_DATA;
    request.access = TU_STORAGE_READ;
    request.device = 0;
    request.partition = 4;
    assert(valid(request, 1, 0));
    request.slots[1] = 1;
    assert(!valid(request, 1, 0));
    request.partition = 16;
    assert(valid(request, 1, 0));
    request.first = 1;
    assert(!valid(request, 1, 0));
    request.first = 0;
    request.kind = TU_STORAGE_BROKER_PARTUUID_DATA;
    assert(valid(request, 1, 0));
    request.partition = 4;
    assert(!valid(request, 1, 0));
    request.slots[1] = 0;
    request.partition = 5;
    assert(valid(request, 1, 0));
    request.kind = TU_STORAGE_BROKER_LABEL_DATA;
    assert(!valid(request, 1, 0)); // embedded NUL
    request.slots[0] = 0x4142434445;
    assert(valid(request, 1, 0));
    request.partition = 4;
    assert(!valid(request, 1, 0)); // nonzero padding
    request.partition = 17;
    assert(!valid(request, 1, 0));
    request = {};
    request.version = TUNIX_STORAGE_SERVICE_VERSION;
    request.size = sizeof(request);
    request.sequence = 1;
    request.operation = TU_STORAGE_BROKER_BOOTSTRAP;
    request.device = 1;
    assert(valid(request, 1, 1) && !valid(request, 1, 0));
    request.operation = TU_STORAGE_BROKER_FINISH;
    assert(!valid(request, 1, 0));
    request.device = 0;
    assert(valid(request, 1, 0));
    puts("PASS: storage broker rights ceilings, transactional config and copied control records");
}
