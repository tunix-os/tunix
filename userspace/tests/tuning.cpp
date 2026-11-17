#include <tunix/capability.h>
#include <tunix.h>
#include <tunix/sysctl.h>
#include <stdio.h>
#include <sys/mman.h>
#include <string.h>
#if TUNIX_SELF_TESTS
namespace {
void check(bool value) {
    if (!value) {
        printf("runtime-tuning: FAILED errno=%d\n", errno);
        _exit(97);
    }
}

tunix_sysctl_request request(unsigned operation, const char* name) {
    tunix_sysctl_request r{};
    r.version = TUNIX_SYSCTL_VERSION;
    r.bytes = sizeof(r);
    r.operation = operation;
    strcpy(r.name, name);
    return r;
}
}

extern "C" void tuning_tests() {
    auto batch = request(TU_SYSCTL_READ, "vm.page_batch_pages");
    check(!tunix_sysctl(&batch) && batch.minimum == 1 && batch.maximum == 64);
    const auto batch_original = batch.value;
    batch = request(TU_SYSCTL_WRITE, "vm.page_batch_pages");
    batch.value = 1;
    check(!tunix_sysctl(&batch));
    batch.value = 65;
    batch.flags = 0;
    check(tunix_sysctl(&batch) == -1 && errno == ERANGE);
    batch.value = batch_original;
    check(!tunix_sysctl(&batch));
    auto r = request(TU_SYSCTL_READ, "vm.readahead_pages");
    check(!tunix_sysctl(&r) && r.maximum == 64 && !strcmp(r.unit, "pages"));
    const auto original = r.value, generation = r.generation;
    r = request(TU_SYSCTL_WRITE, "vm.readahead_pages");
    r.value = 0;
    r.generation = generation;
    check(!tunix_sysctl(&r) && !r.value && r.generation > generation);
    r = request(TU_SYSCTL_WRITE, "vm.readahead_pages");
    r.value = original;
    r.generation = generation;
    check(tunix_sysctl(&r) == -1 && errno == EAGAIN);
    r.generation = 0;
    r.value = 65;
    check(tunix_sysctl(&r) == -1 && errno == ERANGE);
    r.value = original;
    check(!tunix_sysctl(&r));
    r = request(TU_SYSCTL_READ, "vm.read_ahead_windows");
    check(!tunix_sysctl(&r) && r.minimum == 0 && r.maximum == 4);
    const auto windows_original = r.value;
    r = request(TU_SYSCTL_WRITE, "vm.read_ahead_windows");
    r.value = 0;
    check(!tunix_sysctl(&r));
    r.flags = 0;
    r.value = 5;
    check(tunix_sysctl(&r) == -1 && errno == ERANGE);
    r.value = windows_original;
    check(!tunix_sysctl(&r));
    r = request(TU_SYSCTL_READ, "vm.write_ahead_windows");
    check(!tunix_sysctl(&r) && r.minimum == 0 && r.maximum == 2);
    const auto write_windows_original = r.value;
    r = request(TU_SYSCTL_WRITE, "vm.write_ahead_windows");
    r.value = 0;
    check(!tunix_sysctl(&r));
    r.flags = 0;
    r.value = 3;
    check(tunix_sysctl(&r) == -1 && errno == ERANGE);
    r.value = write_windows_original;
    check(!tunix_sysctl(&r));
    r = request(TU_SYSCTL_READ, "vm.read_zero_full");
    check(!tunix_sysctl(&r) && r.minimum == 0 && r.maximum == 1);
    const auto zero_original = r.value;
    r = request(TU_SYSCTL_WRITE, "vm.read_zero_full");
    r.value = 2;
    check(tunix_sysctl(&r) == -1 && errno == ERANGE);
    r.flags = 0;
    r.value = zero_original;
    check(!tunix_sysctl(&r));
    r = request(TU_SYSCTL_READ, "vm.io_completion_pages");
    check(!tunix_sysctl(&r) && r.minimum == 1 && r.maximum == 64);
    const auto completion_original = r.value;
    r = request(TU_SYSCTL_WRITE, "vm.io_completion_pages");
    r.value = 0;
    check(tunix_sysctl(&r) == -1 && errno == ERANGE);
    r.flags = 0;
    r.value = completion_original;
    check(!tunix_sysctl(&r));
    r = request(TU_SYSCTL_READ, "fs.ext2.reclaim_blocks");
    check(!tunix_sysctl(&r) && r.minimum == 1 && r.maximum == 4096 && !strcmp(r.unit, "blocks"));
    const auto reclaim_original = r.value;
    r = request(TU_SYSCTL_WRITE, "fs.ext2.reclaim_blocks");
    r.value = 1;
    check(!tunix_sysctl(&r) && r.value == 1);
    r.value = 0;
    r.flags = 0;
    check(tunix_sysctl(&r) == -1 && errno == ERANGE);
    r.value = 4097;
    check(tunix_sysctl(&r) == -1 && errno == ERANGE);
    r.value = reclaim_original;
    check(!tunix_sysctl(&r));
    r = request(TU_SYSCTL_READ, "fs.ext2.reservation_blocks");
    check(!tunix_sysctl(&r) && r.minimum == 0 && r.maximum == 256 && !strcmp(r.unit, "blocks"));
    const auto reservation_original = r.value;
    r = request(TU_SYSCTL_WRITE, "fs.ext2.reservation_blocks");
    r.value = 0;
    check(!tunix_sysctl(&r));
    r.value = 257;
    r.flags = 0;
    check(tunix_sysctl(&r) == -1 && errno == ERANGE);
    r.value = reservation_original;
    check(!tunix_sysctl(&r));
    r = request(TU_SYSCTL_READ, "vm.dirty_age_ms");
    check(!tunix_sysctl(&r) && r.minimum == 0 && r.maximum == 60000 && !strcmp(r.unit, "ms"));
    const auto age_original = r.value;
    r = request(TU_SYSCTL_WRITE, "vm.dirty_age_ms");
    r.value = 0;
    check(!tunix_sysctl(&r));
    r.flags = 0;
    r.value = 60001;
    check(tunix_sysctl(&r) == -1 && errno == ERANGE);
    r.value = age_original;
    check(!tunix_sysctl(&r));
    r = request(TU_SYSCTL_READ, "vm.read_inflight");
    check(!tunix_sysctl(&r) && r.minimum == 1 && r.maximum == 4);
    const auto depth_original = r.value;
    const unsigned depths[] = {0, 1, 4, 5};
    for (unsigned depth : depths) {
        r = request(TU_SYSCTL_WRITE, "vm.read_inflight");
        r.value = depth;
        const auto result = tunix_sysctl(&r);
        check(depth == 0 || depth == 5 ? result == -1 && errno == ERANGE : !result);
    }
    r = request(TU_SYSCTL_WRITE, "vm.read_inflight");
    r.value = depth_original;
    check(!tunix_sysctl(&r));
    r = request(TU_SYSCTL_WRITE, "vm.ext2_peak_publishers");
    check(tunix_sysctl(&r) == -1 && errno == EPERM);
    auto* protected_request = static_cast<tunix_sysctl_request*>(
        mmap(nullptr, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    check(protected_request != MAP_FAILED);
    *protected_request = request(TU_SYSCTL_WRITE, "vm.readahead_pages");
    protected_request->value = 0;
    check(!mprotect(protected_request, 4096, PROT_READ));
    check(tunix_sysctl(protected_request) == -1 && errno == EFAULT);
    r = request(TU_SYSCTL_READ, "vm.readahead_pages");
    check(!tunix_sysctl(&r) && !r.value);
    check(!munmap(protected_request, 4096));
    r = request(TU_SYSCTL_WRITE, "vm.readahead_pages");
    r.value = original;
    check(!tunix_sysctl(&r));
    uint64_t cursor = 0;
    unsigned count = 0;
    for (;;) {
        r = request(TU_SYSCTL_NEXT, "");
        r.cursor = cursor;
        if (tunix_sysctl(&r)) {
            check(errno == ENOENT);
            break;
        }
        check(r.cursor > cursor && r.name[0] && r.minimum <= r.value && r.value <= r.maximum);
        cursor = r.cursor;
        ++count;
    }
    check(count >= 5);
    // An unknown operation safely distinguishes passing the root admission gate
    // (EINVAL) from rejection by that gate (EPERM), without a power transition.
    const auto probe_power = [] {
        return tunix_syscall6(TU_POWER_CONTROL, UINT32_MAX, 0, 0, 0, 0, 0);
    };
    check(probe_power() == -EINVAL);
    for (unsigned confined = 0; confined < 2; ++confined) {
        const auto child = fork();
        check(child >= 0);
        if (!child) {
            check(probe_power() == -EINVAL);
            if (confined)
                check(!tunix_cap_enter());
            else
                check(!setuid(1001));
            check(probe_power() == -EPERM);
            r = request(TU_SYSCTL_WRITE, "vm.readahead_pages");
            r.value = original;
            check(tunix_sysctl(&r) == -1 && errno == EPERM);
            r = request(TU_SYSCTL_READ, "vm.readahead_pages");
            if (confined)
                check(tunix_sysctl(&r) == -1 && errno == EPERM);
            else
                check(!tunix_sysctl(&r));
            _exit(0);
        }
        int status;
        check(waitpid(child, &status, 0) == child && !status);
    }
    puts("userspace: runtime sysctl bounds, generation, authority and readback passed");
}
#else
extern "C" void tuning_tests() {}
#endif
