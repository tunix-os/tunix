#include "../userspace/services/storage/policy.hpp"
#include "../userspace/services/storage/protocol.hpp"
#include <cassert>
#include <cerrno>
#include <cstring>
#include <cstdio>
#include <initializer_list>
using namespace service::storage;
int main() {
    Policy policy;
    const char text[] = "# startup policy\nworkers=4\nroot_rights=47\nadmin_rights=6\n";
    assert(!policy.parse(text, sizeof(text) - 1) && policy.workers == 4);
    assert(policy.permits(0, TU_STORAGE_LAYOUT | TU_STORAGE_LAYOUT_META));
    assert(policy.permits(1000, TU_STORAGE_READ | TU_STORAGE_WRITE));
    assert(!policy.permits(1000, TU_STORAGE_LAYOUT) && !policy.permits(0, TU_STORAGE_DELEGATE));
    for (const char* invalid : {"workers=0", "workers=5", "workers=2\nworkers=3", "admin_rights=62",
                                "root_rights=64", "root_rights=16", "unknown=2", "workers=1x", "workers=", "workers=9999999999999"}) {
        assert(policy.parse(invalid, strlen(invalid)) == EINVAL);
        assert(policy.workers == 4 && policy.admin_rights == 6); // Failed parse publishes nothing.
    }
    tunix_storage_service_request request{};
    request.version = TUNIX_STORAGE_SERVICE_VERSION;
    request.size = sizeof(request);
    request.sequence = 1;
    request.operation = TU_STORAGE_BROKER_OPEN;
    request.kind = TU_STORAGE_BROKER_DATA;
    request.device = 1;
    request.access = TU_STORAGE_READ;
    assert(valid(request, 1, 0) && !valid(request, 2, 0) && !valid(request, 0, 0) && !valid(request, 1, 1));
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
