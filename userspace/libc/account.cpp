#include <grp.h>
#include <pwd.h>
#include <string.h>

namespace {
// Bootstrap metadata only: credentials/authorization remain kernel-owned.
// No password authentication or mutable user database is provided by libc.
#if TUNIX_BASH
constexpr char root_text[] = "root\0!\0root\0/\0/bin/bash";
#else
constexpr char root_text[] = "root\0!\0root\0/\0/bin/sh";
#endif
thread_local passwd entry;
thread_local char storage[sizeof(root_text)];
unsigned group_cursor, passwd_cursor;

int lookup(bool found, passwd* output, char* buffer, size_t bytes, passwd** result) {
    *result = nullptr;
    if (!found) {
        return 0;
    }
    if (bytes < sizeof(root_text)) {
        return ERANGE;
    }
    memcpy(buffer, root_text, sizeof(root_text));
    *output = {buffer, buffer + 5, 0, 0, buffer + 7, buffer + 12, buffer + 14};
    *result = output;
    return 0;
}
}

extern "C" {
int getpwuid_r(uid_t uid, passwd* output, char* buffer, size_t bytes, passwd** result) {
    return lookup(uid == 0, output, buffer, bytes, result);
}

int getpwnam_r(const char* name, passwd* output, char* buffer, size_t bytes, passwd** result) {
    return lookup(!strcmp(name, "root"), output, buffer, bytes, result);
}

passwd* getpwuid(uid_t uid) {
    passwd* result;
    const int error = getpwuid_r(uid, &entry, storage, sizeof(storage), &result);
    if (error) {
        errno = error;
    }
    return result;
}

passwd* getpwnam(const char* name) {
    passwd* result;
    const int error = getpwnam_r(name, &entry, storage, sizeof(storage), &result);
    if (error) {
        errno = error;
    }
    return result;
}
}

extern "C" group* getgrgid(gid_t gid) {
    if (gid != 0) return nullptr;
    static thread_local char name[] = "root";
    static thread_local char password[] = "!";
    static thread_local char* members[1];
    static thread_local group result;
    result = {name, password, 0, members};
    return &result;
}
extern "C" group* getgrnam(const char* name) {
    return !strcmp(name, "root") ? getgrgid(0) : nullptr;
}

// Enumeration describes the same bootstrap metadata as keyed lookup. It never
// fabricates root records for unrelated kernel credential IDs.
extern "C" void setgrent() { __atomic_store_n(&group_cursor, 0u, __ATOMIC_RELAXED); }
extern "C" void endgrent() { __atomic_store_n(&group_cursor, 1u, __ATOMIC_RELAXED); }
extern "C" group* getgrent() {
    return __atomic_exchange_n(&group_cursor, 1u, __ATOMIC_RELAXED) ? nullptr : getgrgid(0);
}

extern "C" void setpwent() { __atomic_store_n(&passwd_cursor, 0u, __ATOMIC_RELAXED); }
extern "C" void endpwent() { __atomic_store_n(&passwd_cursor, 1u, __ATOMIC_RELAXED); }
extern "C" passwd* getpwent() {
    return __atomic_exchange_n(&passwd_cursor, 1u, __ATOMIC_RELAXED) ? nullptr : getpwuid(0);
}
