// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "../services/edu/device.hpp"
#include "../services/reference/runtime.hpp"
#include <sys/resource.h>
#include <sys/socket.h>
#include <string.h>

#if TUNIX_IOMMU_RETIRE_TEST
namespace {
using edu::call;
using edu::check;
using edu::request;
using service_reference::monotonic_ns;

void pause_ms(unsigned milliseconds) {
    timespec delay{milliseconds / 1000, long(milliseconds % 1000) * 1000000};
    nanosleep(&delay, nullptr);
}

struct Lease {
    int supervisor, ticket;
    uint64_t generation;
};

Lease lease(int manager, unsigned id = 0) {
    auto r = edu::lease_request(manager, id);
    check(call(manager, r), "retirement lease");
    return {r.descriptors[0], r.descriptors[1], r.generation};
}

tunix_device_request terminal(int handle, unsigned phase = TUNIX_DEVICE_RETIRED) {
    const auto deadline = monotonic_ns() + 8000000000;
    tunix_device_request r{};
    do {
        r = request(TUNIX_DEVICE_STATUS);
        check(call(handle, r), "retirement status");
        if (r.state == phase) {
            return r;
        }
        pause_ms(1);
    } while (monotonic_ns() < deadline);
    check(false, "retirement deadline");
    return r;
}

void collect(pid_t pid, int signal = 0) {
    int status;
    check(waitpid(pid, &status, 0) == pid &&
              (signal ? WIFSIGNALED(status) && WTERMSIG(status) == signal
                      : WIFEXITED(status) && !WEXITSTATUS(status)),
          "retirement child exit");
}

void discard(int a, int b = -1, int c = -1) {
    for (int fd = 3; fd < TU_OPEN_MAX; ++fd) {
        if (fd != a && fd != b && fd != c) {
            close(fd);
        }
    }
}

void send_rejected(int handle) {
    int pair[2];
    check(!socketpair(AF_UNIX, SOCK_SEQPACKET, 0, pair), "SCM test pair");
    char byte = 1;
    iovec io{&byte, 1};
    alignas(cmsghdr) unsigned char control[CMSG_SPACE(sizeof(int))]{};
    msghdr message{};
    message.msg_iov = &io;
    message.msg_iovlen = 1;
    message.msg_control = control;
    message.msg_controllen = sizeof(control);
    auto* header = CMSG_FIRSTHDR(&message);
    header->cmsg_level = SOL_SOCKET;
    header->cmsg_type = SCM_RIGHTS;
    header->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(header), &handle, sizeof(handle));
    check(sendmsg(pair[0], &message, 0) == -1 && errno == EPERM, "device SCM_RIGHTS rejected");
    close(pair[0]);
    close(pair[1]);
}
enum class Case { revoke, close, death, fault, stale_mmio, stale_dma, exec };

void exercise(int manager, Case mode) {
    auto l = lease(manager);
    const auto pid = fork();
    check(pid >= 0, "retirement driver fork");
    if (!pid) {
        discard(l.ticket);
        edu::Device d;
        d.claim(l.ticket);
        if (mode == Case::death || mode == Case::fault) {
            if (mode == Case::fault) {
                check(d.transfer(false, 32) && d.transfer(true, 32),
                      "working DMA/IRQ before attributed fault");
            }
            auto* r = reinterpret_cast<volatile uint64_t*>(d.mmio);
            r[0x80 / 8] = 0x40000;
            r[0x88 / 8] = mode == Case::fault ? 0x4000 : 0x2000;
            r[0x90 / 8] = 256;
            r[0x98 / 8] = 3;
            check(r[0x98 / 8] & 1, "in-flight DMA before death/fault");
            if (mode == Case::fault) {
                const auto status = terminal(d.operating);
                check(status.argument == TUNIX_DEVICE_REASON_FAULT, "fault attributed to owner");
            }
            _exit(0);
        }
        if (mode == Case::exec) {
            char* missing[] = {const_cast<char*>("/bin/no-such-device-program"), nullptr};
            check(execve(missing[0], missing, nullptr) == -1 && errno == ENOENT,
                  "failed exec preserves grant");
            check(d.transfer(false, 32), "DMA after failed exec");
            char fd[16];
            snprintf(fd, sizeof(fd), "%d", d.operating);
            char* args[] = {const_cast<char*>("/usr/libexec/drivers/edu-drv"),
                            const_cast<char*>("--retired-exec"), fd, nullptr};
            execve(args[0], args, nullptr);
            check(false, "successful driver exec");
        }
        int status_fd = d.operating;
        if (mode == Case::close) {
            const int copy = dup(d.operating);
            check(copy >= 0, "duplicate operating slot");
            close(d.operating);
            const int irq_copy = dup(d.irq);
            check(irq_copy >= 0, "duplicate IRQ slot");
            close(d.irq); // Neither IRQ slot owns the grant's DMA backing.
            auto r = request(TUNIX_DEVICE_STATUS);
            check(call(copy, r) && r.state == TUNIX_DEVICE_ACTIVE && r.bytes == 8192,
                  "nonfinal slot close preserves grant");
            check(dup2(1, copy) == copy, "dup2 retires final operating slot");
            status_fd = irq_copy;
        } else {
            send_rejected(d.operating);
            auto r = request(TUNIX_DEVICE_REVOKE);
            check(call(d.operating, r) && call(d.operating, r), "idempotent revoke");
            r = request(TUNIX_DEVICE_ARM);
            check(!call(d.irq, r) && errno == EPERM, "late ARM cannot reopen revoked source");
        }
        const auto status = terminal(status_fd);
        check(!status.bytes, "exact arena reclamation");
        if (mode == Case::stale_mmio) {
            (void)d.mmio[0]; // Must SIGSEGV after acknowledged CPU retirement.
            check(false, "stale MMIO remained accessible");
        }
        if (mode == Case::stale_dma) {
            (void)d.arena[0];
            check(false, "stale DMA remained accessible");
        }
        const auto child = fork();
        check(child >= 0, "fork after retirement");
        if (!child) {
            _exit(0);
        }
        collect(child);
        _exit(0);
    }
    close(l.ticket);
    collect(pid, mode == Case::stale_mmio || mode == Case::stale_dma ? SIGSEGV : 0);
    const auto status = terminal(l.supervisor);
    check(!status.bytes && status.generation == l.generation, "generation retirement");
    close(l.supervisor);
}

void quota(int manager) {
    // Keep more than the former 64 grants alive. The descriptor limit now
    // controls admission, independently of the number of real devices.
    constexpr unsigned sample = 97;
    int held[sample];
    uint64_t generation = 0;
    for (int& fd : held) {
        auto l = lease(manager);
        check(l.generation > generation, "fresh non-recycled generation");
        generation = l.generation;
        fd = l.supervisor;
        close(l.ticket); // Last unclaimed ticket cancels its lease.
        check(!terminal(l.supervisor).bytes, "unclaimed lease has no DMA backing");
    }
    rlimit saved;
    check(!getrlimit(RLIMIT_NOFILE, &saved), "read supervisor descriptor limit");
    const rlimit exhausted{0, saved.rlim_max};
    check(!setrlimit(RLIMIT_NOFILE, &exhausted), "deny new lease descriptors");
    auto r = edu::lease_request(manager);
    check(!call(manager, r) && errno == EMFILE, "atomic lease descriptor admission");
    check(!setrlimit(RLIMIT_NOFILE, &saved), "restore supervisor descriptor limit");
    // Unpublished grants can be awaiting asynchronous group reclamation.
    const auto rollback = monotonic_ns() + 1000000000;
    do {
        r = request(TUNIX_DEVICE_STATUS);
        check(call(3, r) && r.argument >= sample && !r.bytes, "retained metadata accounting");
        if (r.argument == sample)
            break;
        pause_ms(1);
    } while (monotonic_ns() < rollback);
    check(r.argument == sample, "failed publication leaves no grant");
    for (const int fd : held) {
        close(fd);
    }
    const auto deadline = monotonic_ns() + 1000000000;
    do {
        r = request(TUNIX_DEVICE_STATUS);
        check(call(3, r), "released metadata accounting");
        if (!r.argument) {
            break;
        }
        pause_ms(1);
    } while (monotonic_ns() < deadline);
    check(!r.argument && !r.bytes, "metadata charge release");
    printf("device-user: retained quota/generation/reclamation passed\n");
}

void posted_writes(int manager) {
    auto l = lease(manager);
    int go[2], ready[2];
    check(!pipe(go) && !pipe(ready), "posted-write pipes");
    const auto pid = fork();
    check(pid >= 0, "posted-write driver fork");
    if (!pid) {
        discard(l.ticket, go[0], ready[1]);
        edu::Device d;
        d.claim(l.ticket);
        char byte = 1;
        check(write(ready[1], &byte, 1) == 1 && read(go[0], &byte, 1) == 1, "posted-write barrier");
        auto* r = reinterpret_cast<volatile uint64_t*>(d.mmio);
        r[0x80 / 8] = 0x40000;
        r[0x88 / 8] = 0x2000;
        r[0x90 / 8] = 256;
        r[0x98 / 8] = 3;
        check(!(r[0x98 / 8] & 1), "held doorbell is invisible to idle polling");
        _exit(0); // Cleanup must read back before accepting an idle observation.
    }
    close(l.ticket);
    close(go[0]);
    close(ready[1]);
    char byte;
    check(read(ready[0], &byte, 1) == 1, "posted-write driver ready");
    printf("device-user: QEMU posted-write injection ready\n");
    fflush(stdout);
    char line[8]{};
    check(read(0, line, sizeof(line)) >= 1 && line[0] == 'p', "host posted-write injection");
    check(write(go[1], &byte, 1) == 1, "posted-write release");
    close(go[1]);
    close(ready[0]);
    collect(pid);
    check(!terminal(l.supervisor).bytes, "posted-write drain permits reclamation");
    close(l.supervisor);
    exercise(manager, Case::revoke);
    printf("device-user: posted-write retirement and safe reuse passed\n");
}

void unit_overflow(int manager, bool split) {
    auto candidate = edu::catalog(manager);
    if (split) {
        candidate = edu::catalog(manager, candidate.epoch, candidate.record);
    }
    Lease grants[2];
    pid_t children[2];
    int ready[2], stop[2];
    check(!pipe(ready) && !pipe(stop), "unit containment pipes");
    for (unsigned i = 0; i < 2; ++i) {
        grants[i] = lease(manager, i);
        children[i] = fork();
        check(children[i] >= 0, "unit containment driver fork");
        if (!children[i]) {
            discard(grants[i].ticket, ready[1], stop[0]);
            edu::Device d;
            d.claim(grants[i].ticket);
            const char byte = 1;
            check(write(ready[1], &byte, 1) == 1, "unit containment driver ready");
            char command;
            check(read(stop[0], &command, 1) == 0, "unit containment release");
            if (split && i == 0) {
                auto status = request(TUNIX_DEVICE_STATUS);
                check(call(d.operating, status) && status.state == TUNIX_DEVICE_ACTIVE,
                      "unaffected engine grant stays active");
                check(d.transfer(false, 32) && d.transfer(true, 32),
                      "unaffected engine DMA/IRQ after peer overflow");
                printf("device-user: unaffected engine DMA/IRQ after peer overflow passed\n");
                _exit(0);
            }
            const auto status = terminal(d.operating, TUNIX_DEVICE_QUARANTINED);
            check(status.bytes == 8192 && status.argument == TUNIX_DEVICE_REASON_UNIT_FAULT,
                  "unit closure retains each driver arena");
            _exit(0);
        }
        close(grants[i].ticket);
    }
    close(ready[1]);
    close(stop[0]);
    char byte;
    check(read(ready[0], &byte, 1) == 1 && read(ready[0], &byte, 1) == 1,
          "both unit drivers active");
    close(ready[0]);
    printf("device-user: QEMU retirement injection ready\n");
    fflush(stdout);
    char line[8]{};
    check(read(0, line, sizeof(line)) >= 1 && line[0] == (split ? 'm' : 'o'),
          "unit fault injection");
    close(stop[1]);
    for (unsigned i = 0; i < 2; ++i) {
        collect(children[i]);
        if (split && i == 0) {
            check(!terminal(grants[i].supervisor).bytes, "unaffected grant reclaims arena");
            close(grants[i].supervisor);
            continue;
        }
        const auto status = terminal(grants[i].supervisor, TUNIX_DEVICE_QUARANTINED);
        check(status.bytes == 8192 && status.argument == TUNIX_DEVICE_REASON_UNIT_FAULT,
              "all unit grants quarantined");
        close(grants[i].supervisor);
    }
    auto r = edu::select(TUNIX_DEVICE_LEASE, candidate);
    check(!call(manager, r) && errno == EPERM, "unit closure rejects new leases");
    if (split) {
        exercise(manager, Case::revoke);
        printf(
            "device-user: peer overflow isolated; unaffected engine regrant/retirement passed\n");
    } else {
        printf("device-user: unit overflow revoked both drivers and preserved OS progress\n");
    }
}

void injection(int manager) {
    auto l = lease(manager, 1);
    int go[2], ready[2];
    check(!pipe(go) && !pipe(ready), "injection pipes");
    const auto pid = fork();
    check(pid >= 0, "injection driver fork");
    if (!pid) {
        discard(l.ticket, go[0], ready[1]);
        edu::Device d;
        d.claim(l.ticket);
        char byte = 1;
        check(write(ready[1], &byte, 1) == 1 && read(go[0], &byte, 1) == 1, "injection barrier");
        auto* r = reinterpret_cast<volatile uint64_t*>(d.mmio);
        r[0x80 / 8] = 0x40000;
        r[0x88 / 8] = 0x2000;
        r[0x90 / 8] = 256;
        r[0x98 / 8] = 3;
        check(r[0x98 / 8] & 1, "injection DMA started");
        check(write(ready[1], &byte, 1) == 1, "injection DMA publication");
        _exit(0);
    }
    close(l.ticket);
    close(go[0]);
    close(ready[1]);
    char byte;
    check(read(ready[0], &byte, 1) == 1, "injection driver ready");
    auto before = request(TUNIX_DEVICE_STATUS);
    check(call(3, before), "fault baseline");
    printf("device-user: QEMU retirement injection ready\n");
    fflush(stdout);
    // Host QMP sets the fault fixture after activation, then sends q/t + Enter.
    char line[8]{};
    check(read(0, line, sizeof(line)) >= 1 && (line[0] == 'q' || line[0] == 't' || line[0] == 'r'),
          "host-selected retirement injection");
    check(write(go[1], &byte, 1) == 1 && read(ready[0], &byte, 1) == 1, "injection DMA running");
    close(go[1]);
    close(ready[0]);
    collect(pid);
    if (line[0] == 't') {
        // The host requires a fail-stop, and rejects reaching normal userspace.
        (void)terminal(l.supervisor);
        check(false, "stalled invalidation incorrectly completed");
    }
    // The host leaves EDU busy for longer than the kernel's two-second drain
    // budget. STATUS and repeated REVOKE must not wait for that control mutex.
    if (line[0] == 'q') {
        const auto start = monotonic_ns();
        auto progress = request(TUNIX_DEVICE_STATUS);
        check(call(l.supervisor, progress) && progress.state == TUNIX_DEVICE_REVOKING &&
                  progress.bytes == 8192,
              "status observes in-progress busy retirement");
        progress = request(TUNIX_DEVICE_REVOKE);
        check(call(l.supervisor, progress) && monotonic_ns() - start < 1000000000,
              "status/revoke progress independently of device drain");
        printf("device-user: status/revoke progressed during busy retirement\n");
        exercise(manager, Case::fault);
        progress = request(TUNIX_DEVICE_STATUS);
        check(call(l.supervisor, progress) && progress.state == TUNIX_DEVICE_REVOKING,
              "independent DMA/IRQ/fault retirement completes before busy peer drain");
        printf(
            "device-user: independent activation/DMA/IRQ/fault retirement during busy drain passed\n");
    }
    auto status = terminal(l.supervisor, TUNIX_DEVICE_QUARANTINED);
    check(status.bytes == 8192 && status.argument == (line[0] == 'r' ? TUNIX_DEVICE_REASON_READBACK
                                                                     : TUNIX_DEVICE_REASON_BUSY),
          "unproven reuse quarantined with retained arena");
    if (line[0] == 'r') {
        printf("device-user: missing readback refused reuse and retained backing\n");
    }
    auto r = edu::lease_request(manager, 1);
    check(!call(manager, r) && errno == EBUSY, "quarantined requester cannot be reused");
    pause_ms(6000); // Allow the intentionally late real EDU DMA callback to fire.
    r = request(TUNIX_DEVICE_STATUS);
    check(call(3, r) && r.argument == 1 && r.bytes == 8192 && r.sequence >= before.sequence,
          "late DMA denied with exact quarantine charge");
    status = terminal(l.supervisor, TUNIX_DEVICE_QUARANTINED);
    check(status.bytes == 8192, "late completion cannot release quarantine");
    close(l.supervisor);
    printf("device-user: late DMA blocked; quarantined arena retained\n");
}

pid_t manager_loss(int manager) {
    auto l = lease(manager);
    int gone[2], ready[2];
    check(!pipe(gone) && !pipe(ready), "manager-loss pipes");
    const auto pid = fork();
    check(pid >= 0, "manager-loss fork");
    if (!pid) {
        discard(l.ticket, gone[0], ready[1]);
        edu::Device d;
        d.claim(l.ticket);
        const char byte = 1;
        check(write(ready[1], &byte, 1) == 1, "manager-loss ready");
        close(ready[1]);
        char buffer;
        check(read(gone[0], &buffer, 1) == 0, "manager file table gone");
        const auto status = terminal(d.operating);
        check(!status.bytes && status.argument == TUNIX_DEVICE_REASON_OWNER_LOST,
              "manager loss revokes living driver");
        printf("device-user: manager death revoked living driver\n");
        _exit(0);
    }
    close(l.ticket);
    close(l.supervisor);
    close(gone[0]);
    close(ready[1]);
    char byte;
    check(read(ready[0], &byte, 1) == 1, "manager-loss driver readiness");
    close(ready[0]);
    // gone[1] deliberately lives until this manager exits. Quarantined device 1
    // cannot block independent device 0's activation or owner-loss retirement.
    return pid;
}
}

extern "C" int device_retirement_tests(int manager) {
    exercise(manager, Case::revoke);
    exercise(manager, Case::close);
    exercise(manager, Case::death);
    exercise(manager, Case::fault);
    exercise(manager, Case::stale_mmio);
    exercise(manager, Case::stale_dma);
    exercise(manager, Case::exec);
    printf("device-user: revoke/close/death/fault/stale-mapping/exec passed\n");
    quota(manager);
    posted_writes(manager);
    printf("device-user: QEMU retirement profile ready\n");
    fflush(stdout);
    char profile[8]{};
    check(read(0, profile, sizeof(profile)) >= 1, "host retirement profile");
    if (profile[0] == 'o' || profile[0] == 'm') {
        const bool split = profile[0] == 'm';
        unit_overflow(manager, split);
        // Negative report denotes no orphan and one retained quarantine.
        return split ? -2 : 0;
    }
    check(profile[0] == 'q' || profile[0] == 't' || profile[0] == 'r', "retirement profile value");
    injection(manager);
    return manager_loss(manager);
}
#else
extern "C" int device_retirement_tests(int) {
    return 0;
}
#endif
