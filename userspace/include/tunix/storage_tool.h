// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

/** @file
 * Single-threaded CLI adapter for scoped storage targets. Names select objects; inherited discovery,
 * authenticated broker policy and immutable kernel grants confer authority.
 * Image paths continue to use upstream regular-file behavior. */
#ifndef TUNIX_STORAGE_TOOL_H
#define TUNIX_STORAGE_TOOL_H
#ifdef __tunix__
#include <tunix/storage_service.h>
#include <sys/ioctl.h>
#include <fcntl.h>
#include <errno.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <termios.h>
#include <unistd.h>

static inline int tu_storage_geometry(int fd, struct tunix_storage_geometry *g)
{
    int saved = errno, rc = ioctl(fd, TUNIX_STORAGE_GEOMETRY, g);
    errno = saved;
    return !rc && g->version == TUNIX_STORAGE_VERSION && g->size == sizeof(*g);
}
static inline int tu_storage_layout(int fd)
{
    struct tunix_storage_geometry g;
    return tu_storage_geometry(fd, &g) && (g.flags & TU_STORAGE_GEOMETRY_LAYOUT);
}
/* A staging barrier publishes no media state. Only COMMIT flushes the disk. */
static inline int tu_storage_sync(int fd)
{
    return tu_storage_layout(fd) ? 0 : fsync(fd);
}
static inline int tu_storage_commit(int fd)
{
    struct tunix_storage_request r = {0};
    if (!tu_storage_layout(fd)) return 0;
    r.version = TUNIX_STORAGE_VERSION; r.size = sizeof(r);
    r.operation = TU_STORAGE_COMMIT; r.handle = fd;
    return tunix_storage_control(&r);
}
static volatile sig_atomic_t tu_storage_interrupted;
static void tu_storage_interrupt(int signo) { tu_storage_interrupted = signo; }
/* Read the controlling terminal, not sfdisk's script stdin. Restore echo and
 * original signal dispositions before propagating cancellation. */
static inline int tu_storage_password(char *out, size_t capacity)
{
    const int signals[] = {SIGINT, SIGQUIT, SIGTERM, SIGHUP, SIGTSTP};
    struct sigaction saved[5], action = {0};
    struct termios original, hidden;
    size_t length = 0, installed = 0;
    int fd = open("/dev/tty", O_RDWR | O_CLOEXEC), error = 0, overflow = 0, signo;
    if (fd < 0) return -1;
    if (tcgetattr(fd, &original)) { error = errno; goto done; }
    hidden = original; hidden.c_lflag &= ~(ECHO | ECHONL);
    action.sa_handler = tu_storage_interrupt; sigemptyset(&action.sa_mask);
    tu_storage_interrupted = 0;
    for (; installed < 5; ++installed)
        if (sigaction(signals[installed], &action, &saved[installed])) { error = errno; goto restore_signals; }
    if (tcsetattr(fd, TCSAFLUSH, &hidden)) { error = errno; goto restore_signals; }
    if (write(fd, "Storage administration password: ", 33) != 33) error = EIO;
    while (!error && !tu_storage_interrupted) {
        char byte;
        ssize_t n = read(fd, &byte, 1);
        if (n < 0 && errno == EINTR) continue;
        if (n != 1) { error = n < 0 ? errno : ENODATA; break; }
        if (byte == '\n') break;
        if (!byte || length + 1 >= capacity) overflow = 1;
        else out[length++] = byte;
    }
    while (tcsetattr(fd, TCSANOW, &original)) {
        if (errno == EINTR) continue;
        if (!error) error = errno;
        break;
    }
    (void) write(fd, "\n", 1);
    if (overflow) error = E2BIG;
restore_signals:
    signo = tu_storage_interrupted;
    while (installed) { --installed; sigaction(signals[installed], &saved[installed], NULL); }
    if (signo) { error = EINTR; raise(signo); }
done:
    close(fd);
    if (error) { explicit_bzero(out, capacity); errno = error; return -1; }
    out[length] = 0;
    return 0;
}
static inline int tu_storage_number(const char **text, uint64_t *value)
{
    const char *s = *text;
    uint64_t n = 0;
    if (*s < '0' || *s > '9') return -1;
    do {
        unsigned digit = (unsigned)(*s++ - '0');
        if (n > (UINT64_MAX - digit) / 10) return -1;
        n = n * 10 + digit;
    } while (*s >= '0' && *s <= '9');
    *text = s; *value = n; return 0;
}

/* Selectors share the mount spelling. Send only the raw identifier in the
 * authenticated record, never grant a client unbounded disk enumeration. */
static inline int tu_storage_selector(const char* text, struct tunix_storage_service_request* r) {
    if (!strncmp(text, "LABEL=", 6)) {
        size_t length = strlen(text + 6);
        if (!length || length > sizeof(r->slots))
            return -1;
        r->kind = TU_STORAGE_BROKER_LABEL_DATA;
        r->partition = (uint32_t)length;
        memcpy(r->slots, text + 6, length);
        return 0;
    }
    int part = !strncmp(text, "PARTUUID=", 9);
    text += part ? 9 : !strncmp(text, "UUID=", 5) ? 5 : 0;
    size_t length = strlen(text);
    unsigned bytes = length == 36 ? 16 : part ? (length == 11 ? 5 : 0) : (length == 9 ? 4 : 0);
    if (!bytes)
        return -1;
    unsigned char* id = (unsigned char*)r->slots;
    for (unsigned i = 0; i < bytes; ++i) {
        if ((bytes == 4 ? i == 2 : bytes == 5 ? i == 4 : i == 4 || i == 6 || i == 8 || i == 10) &&
            *text++ != '-')
            return -1;
        unsigned value = 0;
        for (unsigned n = 0; n < 2; ++n) {
            unsigned char c = *text++;
            if (c >= '0' && c <= '9')
                value = value * 16 + c - '0';
            else if ((c | 32) >= 'a' && (c | 32) <= 'f')
                value = value * 16 + (c | 32) - 'a' + 10;
            else
                return -1;
        }
        id[i] = (unsigned char)value;
    }
    r->partition = bytes;
    r->kind = part ? TU_STORAGE_BROKER_PARTUUID_DATA : TU_STORAGE_BROKER_UUID_DATA;
    return 0;
}
static inline int tu_storage_acquire(const char *name, unsigned kind, unsigned access, int partition_only)
{
    const char *p, *scope_text = getenv("TUNIX_STORAGE_FD");
    uint64_t device, partition = 0, scope;
    struct tunix_storage_service_request r = {0};
    struct tunix_storage_service_reply reply;
    int fd = -1, rc, error;
    if (strncmp(name, "tunix:", 6))
        goto invalid;
    p = name + 6;
    if (strncmp(p, "disk", 4)) {
        if (kind != TU_STORAGE_BROKER_DATA || tu_storage_selector(p, &r))
            goto invalid;
    } else {
        p += 4;
        if (tu_storage_number(&p, &device) || device == UINT64_MAX)
            goto invalid;
        if (*p == 'p') {
            ++p;
            if (tu_storage_number(&p, &partition) || !partition || partition > UINT32_MAX)
                goto invalid;
        }
        if (*p || (partition_only && !partition) || (partition && kind != TU_STORAGE_BROKER_DATA))
            goto invalid;
        r.kind = kind;
        r.device = device + 1;
        r.partition = partition;
    }
    if (!scope_text || tu_storage_number(&scope_text, &scope) || *scope_text || scope > 0x7fffffff) {
        errno = ENOTCONN; return -1;
    }
    r.operation = TU_STORAGE_BROKER_OPEN;
    if (kind == TU_STORAGE_BROKER_EDIT) r.slots[0] = r.slots[1] = UINT64_MAX;
    r.access = access;
    if (geteuid() && tu_storage_password(r.password, sizeof(r.password))) return -1;
    rc = tunix_storage_service_call((int)scope, &r, &reply, -1, &fd);
    error = rc ? errno : reply.error;
    explicit_bzero(r.password, sizeof(r.password));
    if (error) { if (fd >= 0) close(fd); errno = error; return -1; }
    return fd;
invalid:
    errno = EINVAL; return -1;
}
/* Partition tools accept no whole-disk target. The broker validates the
 * current table and grants exactly one relative data descriptor. */
static inline int tu_storage_partition(const char *name, int writable)
{
    return tu_storage_acquire(name, TU_STORAGE_BROKER_DATA,
                              TU_STORAGE_READ | (writable ? TU_STORAGE_WRITE : 0), 1);
}
static inline int tu_storage_open(const char *name, unsigned kind)
{
    return tu_storage_acquire(name, kind, kind == TU_STORAGE_BROKER_DATA ? TU_STORAGE_READ : 0, 0);
}
#else
#define tu_storage_layout(fd) 0
#define tu_storage_sync(fd) fsync(fd)
#define tu_storage_commit(fd) 0
#endif
#endif
