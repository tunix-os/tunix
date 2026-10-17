#include <pwd.h>
#include <string.h>

namespace {
// Bootstrap metadata only: credentials/authorization remain kernel-owned.
// No password authentication or mutable user database is provided by libc.
constexpr char root_text[] = "root\0!\0root\0/\0/bin/bash";
thread_local passwd entry;
thread_local char storage[sizeof(root_text)];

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
