#include <errno.h>
#include <stdint.h>
#include <initializer_list>
#include <grp.h>
#include <pwd.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <tunix/login.h>
#include <tunix/accounts/records.hpp>

#ifndef TUNIX_PASSWD_PATH
#define TUNIX_PASSWD_PATH "/etc/passwd"
#endif
#ifndef TUNIX_GROUP_PATH
#define TUNIX_GROUP_PATH "/etc/group"
#endif

namespace {
namespace records = tunix::accounts;
constexpr size_t record_limit = 65536;
// Enumeration reserves a byte position only after successfully packing a record.
// Each call owns its stream: no database lock spans I/O, fork or a namespace walk.
// Replacing the database during enumeration requires a caller's set*ent restart.
off_t passwd_cursor, group_cursor;

struct Line {
    char* text = nullptr;
    size_t bytes = 0, capacity = 0;

    ~Line() {
        free(text);
    }

    int read(FILE* file) {
        bytes = 0;
        for (;;) {
            const int c = fgetc(file);
            if (c == EOF)
                return ferror(file) ? -(errno ? errno : EIO) : int(bytes != 0);
            if (bytes == record_limit)
                return -EOVERFLOW;
            if (bytes == capacity) {
                const size_t next = capacity ? capacity * 2 : 256;
                void* memory = realloc(text, next);
                if (!memory)
                    return -ENOMEM;
                text = static_cast<char*>(memory);
                capacity = next;
            }
            text[bytes++] = char(c);
            if (c == '\n')
                return 1;
        }
    }
};

char* copy(char*& destination, records::Text text) {
    char* start = destination;
    memcpy(destination, text.data, text.size);
    destination += text.size;
    *destination++ = 0;
    return start;
}

int pack(const records::Passwd& source, passwd* output, char* buffer, size_t size) {
    size_t needed = 5;
    for (unsigned field : {0u, 1u, 4u, 5u, 6u})
        needed += source.value[field].size;
    if (size < needed)
        return ERANGE;
    passwd value{};
    value.pw_name = copy(buffer, source.value[0]);
    value.pw_passwd = copy(buffer, source.value[1]);
    value.pw_uid = source.uid;
    value.pw_gid = source.gid;
    value.pw_gecos = copy(buffer, source.value[4]);
    value.pw_dir = copy(buffer, source.value[5]);
    value.pw_shell = copy(buffer, source.value[6]);
    *output = value;
    return 0;
}

int pack(const records::Group& source, group* output, char* buffer, size_t size) {
    auto members = source.value[3];
    size_t count = members.size ? 1 : 0;
    for (size_t i = 0; i < members.size; ++i)
        count += members.data[i] == ',';
    const size_t padding = (-uintptr_t(buffer)) & (alignof(char*) - 1);
    const size_t table = (count + 1) * sizeof(char*);
    const size_t needed =
        padding + table + source.value[0].size + source.value[1].size + members.size + 3;
    if (size < needed)
        return ERANGE;
    auto** list = reinterpret_cast<char**>(buffer + padding);
    buffer += padding + table;
    group value{};
    value.gr_name = copy(buffer, source.value[0]);
    value.gr_passwd = copy(buffer, source.value[1]);
    value.gr_gid = source.gid;
    value.gr_mem = list;
    size_t start = 0, index = 0;
    for (size_t i = 0; i <= members.size; ++i) {
        if (i == members.size || members.data[i] == ',') {
            if (i > start)
                list[index++] = copy(buffer, {members.data + start, i - start});
            start = i + 1;
        }
    }
    list[index] = nullptr;
    *output = value;
    return 0;
}

// Reentrant lookups leave errno unchanged and publish *result last. Malformed
// records are ignored, as in traditional local passwd/group database readers.
template <class Record, class Entry, class Parse, class Match>
int lookup(const char* path, Entry* output, char* buffer, size_t size, Entry** result, Parse parse,
           Match match, off_t* cursor = nullptr) {
    const int saved = errno;
    *result = nullptr;
    FILE* file = fopen(path, "r");
    if (!file) {
        const int error = errno;
        errno = saved;
        return error;
    }
    Line line;
    int error = 0;
    for (;;) {
        off_t position = cursor ? __atomic_load_n(cursor, __ATOMIC_RELAXED) : 0;
        if (position < 0)
            break;
        if (cursor && fseeko(file, position, SEEK_SET)) {
            error = errno;
            break;
        }
        int status;
        bool found = false;
        Record record{};
        while ((status = line.read(file)) > 0) {
            if (parse(line.text, line.bytes, record) && match(record)) {
                found = true;
                break;
            }
        }
        if (status < 0) {
            error = -status;
            break;
        }
        if (found && (error = pack(record, output, buffer, size)))
            break;
        if (cursor) {
            off_t next = found ? ftello(file) : -1;
            if (found && next < 0) {
                error = errno ? errno : EIO;
                break;
            }
            if (!__atomic_compare_exchange_n(cursor, &position, next, false, __ATOMIC_RELAXED,
                                             __ATOMIC_RELAXED))
                continue;
        }
        if (found)
            *result = output;
        break;
    }
    fclose(file);
    errno = saved;
    return error;
}

struct Storage {
    passwd user{};
    group team{};
    char *passwd_buffer = nullptr, *group_buffer = nullptr;
    size_t passwd_size = 0, group_size = 0;
};

pthread_key_t storage_key;
pthread_once_t storage_once = PTHREAD_ONCE_INIT;
int storage_error;

void destroy_storage(void* pointer) {
    auto* storage = static_cast<Storage*>(pointer);
    free(storage->passwd_buffer);
    free(storage->group_buffer);
    free(storage);
}

void create_key() {
    storage_error = pthread_key_create(&storage_key, destroy_storage);
}

Storage* storage() {
    int error = pthread_once(&storage_once, create_key);
    if (!error)
        error = storage_error;
    if (error) {
        errno = error;
        return nullptr;
    }
    auto* value = static_cast<Storage*>(pthread_getspecific(storage_key));
    if (!value) {
        value = static_cast<Storage*>(calloc(1, sizeof(Storage)));
        if (!value)
            return nullptr;
        error = pthread_setspecific(storage_key, value);
        if (error) {
            free(value);
            errno = error;
            return nullptr;
        }
    }
    return value;
}

template <class Entry, class Lookup>
Entry* buffered(Entry& entry, char*& buffer, size_t& size, Lookup lookup) {
    for (;;) {
        if (!size) {
            buffer = static_cast<char*>(malloc(1024));
            if (!buffer)
                return nullptr;
            size = 1024;
        }
        Entry* result = nullptr;
        const int error = lookup(&entry, buffer, size, &result);
        if (!error)
            return result;
        if (error != ERANGE || size >= record_limit * 8) {
            errno = error;
            return nullptr;
        }
        void* next = realloc(buffer, size * 2);
        if (!next)
            return nullptr;
        buffer = static_cast<char*>(next);
        size *= 2;
    }
}

passwd* user(const char* name, uid_t uid, bool enumerate = false) {
    auto* s = storage();
    if (!s)
        return nullptr;
    return buffered(s->user, s->passwd_buffer, s->passwd_size,
                    [&](passwd* entry, char* buffer, size_t size, passwd** result) {
                        return lookup<records::Passwd>(
                            TUNIX_PASSWD_PATH, entry, buffer, size, result, records::passwd,
                            [&](const auto& r) {
                                return enumerate ||
                                       (name ? records::equal(r.value[0], name) : r.uid == uid);
                            },
                            enumerate ? &passwd_cursor : nullptr);
                    });
}

group* team(const char* name, gid_t gid, bool enumerate = false) {
    auto* s = storage();
    if (!s)
        return nullptr;
    return buffered(s->team, s->group_buffer, s->group_size,
                    [&](group* entry, char* buffer, size_t size, group** result) {
                        return lookup<records::Group>(
                            TUNIX_GROUP_PATH, entry, buffer, size, result, records::group,
                            [&](const auto& r) {
                                return enumerate ||
                                       (name ? records::equal(r.value[0], name) : r.gid == gid);
                            },
                            enumerate ? &group_cursor : nullptr);
                    });
}
}

extern "C" {
int getpwuid_r(uid_t uid, passwd* output, char* buffer, size_t size, passwd** result) {
    return lookup<records::Passwd>(TUNIX_PASSWD_PATH, output, buffer, size, result, records::passwd,
                                   [=](const auto& r) { return r.uid == uid; });
}

int getpwnam_r(const char* name, passwd* output, char* buffer, size_t size, passwd** result) {
    return lookup<records::Passwd>(TUNIX_PASSWD_PATH, output, buffer, size, result, records::passwd,
                                   [=](const auto& r) { return records::equal(r.value[0], name); });
}

int getgrgid_r(gid_t gid, group* output, char* buffer, size_t size, group** result) {
    return lookup<records::Group>(TUNIX_GROUP_PATH, output, buffer, size, result, records::group,
                                  [=](const auto& r) { return r.gid == gid; });
}

int getgrnam_r(const char* name, group* output, char* buffer, size_t size, group** result) {
    return lookup<records::Group>(TUNIX_GROUP_PATH, output, buffer, size, result, records::group,
                                  [=](const auto& r) { return records::equal(r.value[0], name); });
}

passwd* getpwuid(uid_t uid) {
    return user(nullptr, uid);
}

passwd* getpwnam(const char* name) {
    return user(name, 0);
}

group* getgrgid(gid_t gid) {
    return team(nullptr, gid);
}

group* getgrnam(const char* name) {
    return team(name, 0);
}

void setpwent() {
    __atomic_store_n(&passwd_cursor, off_t(0), __ATOMIC_RELAXED);
}

void endpwent() {
    __atomic_store_n(&passwd_cursor, off_t(-1), __ATOMIC_RELAXED);
}

passwd* getpwent() {
    return user(nullptr, 0, true);
}

void setgrent() {
    __atomic_store_n(&group_cursor, off_t(0), __ATOMIC_RELAXED);
}

void endgrent() {
    __atomic_store_n(&group_cursor, off_t(-1), __ATOMIC_RELAXED);
}

group* getgrent() {
    return team(nullptr, 0, true);
}

int getgrouplist(const char* name, gid_t primary, gid_t* groups, int* count) {
    if (*count < 0) {
        errno = EINVAL;
        return -1;
    }
    const int capacity = *count;
    // Stage the unique list, so a malformed/failed database read never looks
    // like a successful partial supplementary credential set to initgroups.
    size_t used = 1, allocated = 16;
    auto* list = static_cast<gid_t*>(malloc(allocated * sizeof(gid_t)));
    if (!list)
        return -1;
    list[0] = primary;
    FILE* file = fopen(TUNIX_GROUP_PATH, "r");
    if (!file) {
        free(list);
        return -1;
    }
    Line line;
    int status;
    while ((status = line.read(file)) > 0) {
        records::Group record{};
        if (!records::group(line.text, line.bytes, record) ||
            !records::member(record.value[3], name))
            continue;
        bool duplicate = false;
        for (size_t i = 0; i < used; ++i)
            duplicate |= list[i] == record.gid;
        if (duplicate)
            continue;
        if (used == allocated) {
            if (allocated == 65536) {
                status = -EOVERFLOW;
                break;
            }
            auto* next = static_cast<gid_t*>(realloc(list, allocated * 2 * sizeof(gid_t)));
            if (!next) {
                status = -ENOMEM;
                break;
            }
            list = next;
            allocated *= 2;
        }
        list[used++] = record.gid;
    }
    fclose(file);
    if (status < 0) {
        free(list);
        errno = -status;
        return -1;
    }
    const size_t copied = used < size_t(capacity) ? used : size_t(capacity);
    if (copied)
        memcpy(groups, list, copied * sizeof(gid_t));
    free(list);
    *count = int(used);
    return used <= size_t(capacity) ? int(used) : -1;
}

int initgroups(const char* name, gid_t primary) {
    // The kernel's declared bound is checked before making any credential edit.
    const long limit = sysconf(_SC_NGROUPS_MAX);
    if (limit < 1 || limit > 65536) {
        errno = EINVAL;
        return -1;
    }
    auto* groups = static_cast<gid_t*>(malloc(size_t(limit) * sizeof(gid_t)));
    if (!groups)
        return -1;
    int count = int(limit);
    const int found = getgrouplist(name, primary, groups, &count);
    int result;
    if (found < 0) {
        if (count > limit)
            errno = EINVAL;
        result = -1;
    } else {
        result = setgroups(size_t(count), groups);
    }
    free(groups);
    return result;
}
}

extern "C" int getlogin_r(char* buffer, size_t size) {
    const int saved = errno;
    tunix_login_identity identity{};
    identity.version = TUNIX_LOGIN_VERSION;
    identity.size = sizeof(identity);
    const int result = tunix_login_control(TU_LOGIN_GET, &identity);
    int error = result ? errno : 0;
    if (!error) {
        const size_t length = strlen(identity.name) + 1;
        if (length > size)
            error = ERANGE;
        else
            memcpy(buffer, identity.name, length);
    }
    errno = saved;
    return error;
}

extern "C" char* getlogin() {
    static thread_local char name[TUNIX_LOGIN_NAME_MAX + 1];
    const int error = getlogin_r(name, sizeof(name));
    if (error) {
        errno = error;
        return nullptr;
    }
    return name;
}
