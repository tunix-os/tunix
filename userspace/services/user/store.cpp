// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "store.hpp"
#include "home.hpp"
#include <tunix/accounts/records.hpp>
#include <tunix/internal/account_ids.hpp>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

namespace service::users {
namespace {
namespace record = tunix::accounts;

struct Input {
    FILE* file;
    Records<char> buffer;
    char* line = nullptr;
    size_t size = 0;

    explicit Input(FILE* input) : file(input) {}

    ~Input() {
        fclose(file);
    }

    int next() {
        size = 0;
        for (;;) {
            const int c = fgetc(file);
            if (c == EOF)
                return ferror(file) ? -(errno ? errno : EIO) : int(size != 0);
            if (size == buffer.size()) {
                constexpr size_t initial = 256;
                if (size > PTRDIFF_MAX / 2)
                    return -EOVERFLOW;
                if (!buffer.grow(size ? size * 2 : initial))
                    return -ENOMEM;
                line = buffer.begin();
            }
            line[size++] = char(c);
            if (c == '\n')
                return 1;
        }
    }
};

bool copy(char* target, size_t capacity, record::Text value) {
    if (value.size >= capacity)
        return false;
    memcpy(target, value.data, value.size);
    target[value.size] = 0;
    return true;
}

bool number64(record::Text text, uint64_t& output) {
    if (!text.size)
        return false;
    uint64_t value = 0;
    for (size_t i = 0; i < text.size; ++i) {
        const unsigned digit = unsigned(text.data[i] - '0');
        if (digit > 9 || value > (UINT64_MAX - digit) / 10)
            return false;
        value = value * 10 + digit;
    }
    output = value;
    return true;
}

int aging(Account& user, const record::Text* fields) {
    for (unsigned i = 0; i < 7; ++i) {
        if (!fields[i].size || record::equal(fields[i], "-1")) {
            user.aging[i] = -1;
        } else {
            uint32_t value;
            if (!record::id(fields[i], value))
                return EINVAL;
            user.aging[i] = value;
        }
    }
    return user.aging[6] == -1 ? 0 : ENOTSUP;
}

// Name references are built after the final passwd row. Group and shadow
// lookups then avoid a full account scan for each entry or membership.
struct AccountNames {
    struct NameSlot {
        const char* name;
        int slot;
    };

    Records<NameSlot> by_name;
    bool built = false;

    int build(const Database& db) {
        if (built)
            return 0;
        if (!by_name.grow(db.accounts.size()))
            return ENOMEM;
        for (size_t i = 0; i < db.accounts.size(); ++i)
            by_name[i] = {db.accounts[i].name, int(i)};
        if (by_name.size() > 1)
            qsort(by_name.begin(), by_name.size(), sizeof(NameSlot),
                  [](const void* left, const void* right) {
                      return strcmp(static_cast<const NameSlot*>(left)->name,
                                    static_cast<const NameSlot*>(right)->name);
                  });
        for (size_t i = 1; i < by_name.size(); ++i)
            if (!strcmp(by_name[i - 1].name, by_name[i].name))
                return EINVAL;
        built = true;
        return 0;
    }

    int find(const char* name) const {
        size_t first = 0, last = by_name.size();
        while (first < last) {
            const auto mid = first + (last - first) / 2;
            const auto order = strcmp(by_name[mid].name, name);
            if (!order)
                return by_name[mid].slot;
            if (order < 0)
                first = mid + 1;
            else
                last = mid;
        }
        return -1;
    }
};

int add_account(Database& db, const record::Passwd& parsed) {
    const int slot = db.account_slot(false);
    if (slot < 0)
        return -slot;
    auto& user = db.accounts[slot];
    user = {};
    user.used = true;
    user.uid = parsed.uid;
    user.gid = parsed.gid;
    if (!copy(user.name, sizeof(user.name), parsed.value[0]) ||
        !copy(user.description, sizeof(user.description), parsed.value[4]) ||
        !copy(user.home, sizeof(user.home), parsed.value[5]) ||
        !copy(user.shell, sizeof(user.shell), parsed.value[6]))
        return EINVAL;
    strcpy(user.hash, "!");
    // Import traditional unshadowed verifiers before redacting projections.
    if (!record::equal(parsed.value[1], "x") && parsed.value[1].size &&
        !copy(user.hash, sizeof(user.hash), parsed.value[1]))
        return EINVAL;
    if (user.uid >= db.next_uid)
        db.next_uid = user.uid + 1;
    return 0;
}

int add_group(Database& db, const AccountNames& names, const record::Group& parsed) {
    const int slot = db.group_slot(false);
    if (slot < 0)
        return -slot;
    auto& group = db.groups[slot];
    group = {};
    group.used = true;
    group.gid = parsed.gid;
    if (!copy(group.name, sizeof(group.name), parsed.value[0]))
        return EINVAL;
    char name[33];
    const auto members = parsed.value[3];
    size_t start = 0;
    for (size_t i = 0; i <= members.size; ++i) {
        if (i != members.size && members.data[i] != ',')
            continue;
        if (i > start) {
            if (!copy(name, sizeof(name), {members.data + start, i - start}))
                return EINVAL;
            const int user = names.find(name);
            if (user < 0)
                return EINVAL;
            if (!group.set(unsigned(user), true))
                return ENOMEM;
        }
        start = i + 1;
    }
    if (group.gid >= db.next_gid)
        db.next_gid = group.gid + 1;
    return 0;
}

bool emit_passwd(FILE* out, const Account& user, const char* prefix) {
    return fprintf(out, "%s%s:x:%u:%u:%s:%s:%s\n", prefix, user.name, user.uid, user.gid,
                   user.description, user.home, user.shell) >= 0;
}

bool emit_group(FILE* out, const Database& db, const Group& group, const char* prefix) {
    if (fprintf(out, "%s%s:x:%u:", prefix, group.name, group.gid) < 0)
        return false;
    bool separator = false;
    for (const auto i : group.members) {
        if (fprintf(out, "%s%s", separator ? "," : "", db.accounts[i].name) < 0)
            return false;
        separator = true;
    }
    return fputc('\n', out) != EOF;
}

bool emit(FILE* out, const Database& db, unsigned kind) {
    if (!kind && fprintf(out, "tunix-accounts:1:%lu:%u:%u\n", (unsigned long)db.revision,
                         db.next_uid, db.next_gid) < 0)
        return false;
    if (kind == 0 || kind == 1)
        for (const auto& user : db.accounts)
            if (user.used && !emit_passwd(out, user, kind ? "" : "p:"))
                return false;
    if (kind == 0 || kind == 2)
        for (const auto& group : db.groups)
            if (group.used && !emit_group(out, db, group, kind ? "" : "g:"))
                return false;
    if (kind == 0 || kind == 3) {
        for (const auto& user : db.accounts) {
            if (!user.used)
                continue;
            if (fprintf(out, "%s%s:%s", kind ? "" : "s:", user.name, user.hash) < 0)
                return false;
            for (auto days : user.aging) {
                if (fputc(':', out) == EOF || (days >= 0 && fprintf(out, "%ld", (long)days) < 0))
                    return false;
            }
            if (fputc('\n', out) == EOF)
                return false;
        }
    }
    return true;
}
}

Store::~Store() {
    if (private_ >= 0)
        close(private_);
    if (etc_ >= 0)
        close(etc_);
}

int Store::open(const char* etc, uid_t owner) {
    if (etc_ >= 0)
        return EBUSY;
    etc_ = ::open(etc, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (etc_ < 0)
        return errno;
    owner_ = owner;
    struct stat info{};
    if (fstat(etc_, &info))
        return errno;
    if (info.st_uid != owner || (info.st_mode & 0022))
        return EPERM;
    if (mkdirat(etc_, "tunix-users", 0700) && errno != EEXIST)
        return errno;
    private_ = openat(etc_, "tunix-users", O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (private_ < 0)
        return errno;
    if (fstat(private_, &info))
        return errno;
    if (info.st_uid != owner || (info.st_mode & 0077))
        return EPERM;
    return 0;
}

int Store::source(int directory, const char* name, bool secret) {
    const int fd = openat(directory, name, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0)
        return -errno;
    struct stat info{};
    int error = 0;
    if (fstat(fd, &info))
        error = errno;
    else if (!S_ISREG(info.st_mode) || info.st_uid != owner_ ||
             (info.st_mode & (secret ? 0077 : 0022)))
        error = EPERM;
    if (error) {
        close(fd);
        return -error;
    }
    return fd;
}

int Store::canonical(Database& db) {
    const int fd = source(private_, "accounts", true);
    if (fd < 0)
        return -fd;
    FILE* file = fdopen(fd, "r");
    if (!file) {
        const int error = errno;
        close(fd);
        return error;
    }
    Input input{file};
    db = {};
    int status = input.next();
    record::Text header[5];
    uint32_t version;
    if (status <= 0 || !record::fields(input.line, input.size, header, 5) ||
        !record::equal(header[0], "tunix-accounts") || !record::id(header[1], version) ||
        version != 1 || !number64(header[2], db.revision) || !record::id(header[3], db.next_uid) ||
        !record::id(header[4], db.next_gid))
        return status < 0 ? -status : EINVAL;
    const uint32_t declared_uid = db.next_uid, declared_gid = db.next_gid;
    Records<uint8_t> seen_shadow;
    AccountNames names;
    unsigned phase = 0;
    while ((status = input.next()) > 0) {
        if (input.size < 3 || input.line[1] != ':')
            return EINVAL;
        const char kind = input.line[0];
        if (kind == 'p' && phase == 0) {
            record::Passwd parsed;
            if (!record::passwd(input.line + 2, input.size - 2, parsed))
                return EINVAL;
            const int error = add_account(db, parsed);
            if (error)
                return error;
        } else if (kind == 'g' && phase <= 1) {
            phase = 1;
            if (const int error = names.build(db))
                return error;
            record::Group parsed;
            if (!record::group(input.line + 2, input.size - 2, parsed))
                return EINVAL;
            const int error = add_group(db, names, parsed);
            if (error)
                return error;
        } else if (kind == 's') {
            phase = 2;
            if (const int error = names.build(db))
                return error;
            if (!seen_shadow.grow(db.accounts.size()))
                return ENOMEM;
            record::Text fields[10];
            char name[33];
            if (!record::fields(input.line, input.size, fields, 10) ||
                !copy(name, sizeof(name), fields[1]))
                return EINVAL;
            const int slot = names.find(name);
            if (slot < 0 || seen_shadow[slot] ||
                !copy(db.accounts[slot].hash, sizeof(db.accounts[slot].hash), fields[2]))
                return EINVAL;
            seen_shadow[slot] = true;
            const int error = aging(db.accounts[slot], fields + 3);
            if (error)
                return error;
        } else {
            return EINVAL;
        }
    }
    if (status < 0)
        return -status;
    if (db.next_uid != declared_uid || db.next_gid != declared_gid)
        return EINVAL;
    for (size_t i = 0; i < db.accounts.size(); ++i)
        if (db.accounts[i].used && (i >= seen_shadow.size() || !seen_shadow[i]))
            return EINVAL;
    return db.validate();
}

int Store::import(Database& db) {
    db = {};
    const int existing = source(etc_, "passwd", false);
    if (existing == -ENOENT) {
        const int group = source(etc_, "group", false), shadow = source(etc_, "shadow", true);
        if (group >= 0)
            close(group);
        if (shadow >= 0)
            close(shadow);
        if (group != -ENOENT || shadow != -ENOENT)
            return EINVAL; // Never overwrite a partial existing installation.
        // No account files exist. Bootstrap the same locked principals as a
        // fresh disk without assuming the list is dense or ordered by slot.
        for (const auto& identity : tunix::accounts::fixed_identities) {
            if (identity.executable && access(identity.executable, F_OK)) {
                if (errno != ENOENT)
                    return errno;
                continue;
            }
            const int user = db.account_slot(false), group = db.group_slot(false);
            if (user < 0 || group < 0)
                return user < 0 ? -user : -group;
            auto& account = db.accounts[user];
            account.used = true;
            account.uid = account.gid = identity.id;
            strcpy(account.name, identity.name);
            strcpy(account.description, identity.name);
            strcpy(account.home, identity.id ? "/nonexistent" : "/root");
            const char* shell = identity.id                     ? "/usr/sbin/nologin"
                                : !access("/usr/bin/zsh", X_OK) ? "/usr/bin/zsh"
                                : !access("/bin/sh", X_OK)      ? "/bin/sh"
                                                                : "/bin/bash";
            strcpy(account.shell, shell);
            strcpy(account.hash, "!");
            db.groups[group].used = true;
            db.groups[group].gid = identity.id;
            strcpy(db.groups[group].name, identity.name);
        }
        return db.validate();
    }
    if (existing < 0)
        return -existing;
    close(existing);
    Records<uint8_t> shadow_seen;
    AccountNames names;
    for (unsigned kind = 0; kind < 3; ++kind) {
        const int fd = source(etc_,
                              kind == 0   ? "passwd"
                              : kind == 1 ? "group"
                                          : "shadow",
                              kind == 2);
        if (fd == -ENOENT && kind == 2)
            continue;
        if (fd < 0)
            return -fd;
        FILE* file = fdopen(fd, "r");
        if (!file) {
            const int error = errno;
            close(fd);
            return error;
        }
        Input input{file};
        if (kind)
            if (const int error = names.build(db))
                return error;
        int status;
        while ((status = input.next()) > 0) {
            if (!input.size || input.line[0] == '#' || input.line[0] == '\n')
                continue;
            int error = 0;
            if (kind == 0) {
                record::Passwd parsed;
                if (!record::passwd(input.line, input.size, parsed))
                    return EINVAL;
                error = add_account(db, parsed);
            } else if (kind == 1) {
                record::Group parsed;
                if (!record::group(input.line, input.size, parsed))
                    return EINVAL;
                error = add_group(db, names, parsed);
            } else {
                if (!shadow_seen.grow(db.accounts.size()))
                    return ENOMEM;
                record::Text fields[9];
                char name[33];
                if (!record::fields(input.line, input.size, fields, 9) ||
                    !copy(name, sizeof(name), fields[0]))
                    return EINVAL;
                const int slot = names.find(name);
                if (slot < 0 || shadow_seen[slot] ||
                    !copy(db.accounts[slot].hash, sizeof(db.accounts[slot].hash), fields[1]))
                    return EINVAL;
                shadow_seen[slot] = true;
                error = aging(db.accounts[slot], fields + 2);
            }
            if (error)
                return error;
        }
        if (status < 0)
            return -status;
    }
    return db.validate();
}

int Store::output(int directory, const char* name, mode_t mode, const Database& db, unsigned kind) {
    char temporary[64];
    if (snprintf(temporary, sizeof(temporary), ".%s.tunix-new", name) >= int(sizeof(temporary)))
        return ENAMETOOLONG;
    // Only the singleton writer touches this root-owned directory. A leftover
    // uncommitted temp is disposable; unlink never follows a planted symlink.
    if (unlinkat(directory, temporary, 0) && errno != ENOENT)
        return errno;
    const int fd =
        openat(directory, temporary, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0)
        return errno;
    FILE* file = fdopen(fd, "w");
    if (!file) {
        const int error = errno;
        close(fd);
        unlinkat(directory, temporary, 0);
        return error;
    }
    int error = 0;
    if (!emit(file, db, kind) || fflush(file) || fchmod(fd, mode) || fsync(fd))
        error = errno ? errno : EIO;
    if (fclose(file) && !error)
        error = errno;
    if (!error && renameat(directory, temporary, directory, name))
        error = errno;
    if (error)
        unlinkat(directory, temporary, 0);
    return error;
}

int Store::project(const Database& db) {
    int error = db.validate();
    if (error)
        return error;
    if ((error = output(etc_, "passwd", 0644, db, 1)) ||
        (error = output(etc_, "group", 0644, db, 2)) ||
        (error = output(etc_, "shadow", 0600, db, 3)))
        return error;
    return fsync(etc_) ? errno : 0;
}

Store::Commit Store::commit(const Database& db, int& error) {
    error = db.validate();
    if (error)
        return Commit::unchanged;
    error = output(private_, "accounts", 0600, db, 0);
    if (error)
        return Commit::unchanged;
    // Once rename succeeds the new canonical value may be visible even if a
    // later fence fails. Report that state, never offer a no-effect retry.
    if (fsync(private_) || fsync(etc_)) {
        error = errno;
        return Commit::repair_required;
    }
    error = project(db);
    return error ? Commit::repair_required : Commit::complete;
}

int Store::load(Database& db) {
    if (private_ < 0)
        return EBADF;
    Database candidate;
    int error = canonical(candidate);
    if (!error) {
        if ((error = recover_home(candidate)) || (error = project(candidate)))
            return error;
    } else {
        if (error != ENOENT)
            return error;
        if ((error = import(candidate)))
            return error;
        if (commit(candidate, error) != Commit::complete)
            return error;
    }
    db = static_cast<Database&&>(candidate);
    return 0;
}
}

namespace service::users {
int Store::needs_setup() {
    const int fd = source(private_, "firstboot", true);
    if (fd == -ENOENT)
        return 0;
    if (fd < 0)
        return fd;
    close(fd);
    return 1;
}

int Store::finish_setup() {
    if (unlinkat(private_, "firstboot", 0) && errno != ENOENT)
        return errno;
    return fsync(private_) ? errno : 0;
}

int Store::prepare_home(const Account& account) {
    char expected[sizeof(account.home)];
    snprintf(expected, sizeof(expected), "/home/%s", account.name);
    if (strcmp(expected, account.home))
        return ENOTSUP;
    // Default homes have a fixed root-owned parent; no arbitrary root path walk.
    const int parent = ::open("/home", O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (parent < 0)
        return errno;
    struct stat info{};
    int error = 0;
    if (fstat(parent, &info))
        error = errno;
    else if (info.st_uid != owner_ || (info.st_mode & 0022))
        error = EPERM;
    if (!error && !fstatat(parent, account.name, &info, AT_SYMLINK_NOFOLLOW))
        error = EEXIST;
    else if (!error && errno != ENOENT)
        error = errno;
    if (error) {
        close(parent);
        return error;
    }
    // The root-only pending record is written before an unexposed home is
    // created. Until commit, the new directory belongs to root, never a future
    // UID whose numeric allocation might subsequently be rolled back.
    const int pending = openat(private_, "pending-home",
                               O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (pending < 0) {
        close(parent);
        return errno;
    }
    char record[128];
    const int bytes =
        snprintf(record, sizeof(record), "%s:%u:%u\n", account.name, account.uid, account.gid);
    if (write(pending, record, size_t(bytes)) != bytes || fsync(pending) || fsync(private_))
        error = errno ? errno : EIO;
    close(pending);
    if (!error && mkdirat(parent, account.name, 0700))
        error = errno;
    if (!error) {
        const int directory =
            openat(parent, account.name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        const int directory_error = directory < 0 ? errno : 0;
        const int skeleton = ::open("/etc/skel", O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (directory_error || (skeleton < 0 && errno != ENOENT))
            error = directory_error ? directory_error : errno;
        else if (skeleton >= 0)
            error = service::users::home::populate(directory, skeleton, owner_);
        if (directory >= 0)
            close(directory);
        if (skeleton >= 0)
            close(skeleton);
    }
    if (!error && fsync(parent))
        error = errno;
    close(parent);
    return error;
}

int Store::recover_home(const Database& db) {
    const int pending = source(private_, "pending-home", true);
    if (pending == -ENOENT)
        return 0;
    if (pending < 0)
        return -pending;
    char text[128];
    const auto bytes = read(pending, text, sizeof(text));
    close(pending);
    record::Text fields[3];
    char name[33];
    uint32_t uid, gid;
    if (bytes <= 0 || bytes == sizeof(text) || !record::fields(text, size_t(bytes), fields, 3) ||
        !copy(name, sizeof(name), fields[0]) || !Database::name_valid(name) ||
        !record::id(fields[1], uid) || !record::id(fields[2], gid))
        return EINVAL;
    const int slot = db.user(name);
    const bool committed =
        slot >= 0 && db.accounts[slot].uid == uid && db.accounts[slot].gid == gid;
    if (slot >= 0 && !committed)
        return ESTALE;
    char expected[257];
    snprintf(expected, sizeof(expected), "/home/%s", name);
    if (committed && strcmp(db.accounts[slot].home, expected))
        return ESTALE;
    const int parent = ::open("/home", O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (parent < 0)
        return errno;
    struct stat info{};
    int error = fstat(parent, &info) ? errno : 0;
    if (!error && (info.st_uid != owner_ || (info.st_mode & 0022)))
        error = EPERM;
    const int home =
        error ? -1 : openat(parent, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (!error && home < 0 && (committed || errno != ENOENT))
        error = errno;
    if (!error && home >= 0) {
        if (fstat(home, &info))
            error = errno;
        else if (info.st_uid != owner_ && (!committed || info.st_uid != uid))
            error = EPERM;
        else if (committed && info.st_uid == owner_) {
            // The pending record proves this still-root-owned directory was
            // prepared privately. Transfer children first, top-level owner last;
            // after publication we never recurse into a user-controlled tree.
            error = service::users::home::transfer(home, owner_, uid, gid);
            if (!error && (fchmod(home, 0700) || fchown(home, uid, gid) || fsync(home)))
                error = errno;
        } else if (!committed) {
            error = service::users::home::discard(home, owner_);
            if (!error && unlinkat(parent, name, AT_REMOVEDIR))
                error = errno;
        }
    }
    if (home >= 0)
        close(home);
    if (!error && fsync(parent))
        error = errno;
    close(parent);
    if (!error && unlinkat(private_, "pending-home", 0))
        error = errno;
    if (!error && fsync(private_))
        error = errno;
    return error;
}
}

namespace service::users {
int Store::autologin() {
    const int fd = source(etc_, "login.conf", false);
    if (fd == -ENOENT)
        return 0;
    if (fd < 0)
        return fd;
    char text[128]{};
    const auto bytes = read(fd, text, sizeof(text) - 1);
    close(fd);
    if (bytes <= 0 || bytes == sizeof(text) - 1)
        return -EINVAL;
    if (!strcmp(text, "mode=autologin\n"))
        return 1;
    if (!strcmp(text, "mode=graphical\n") || !strcmp(text, "mode=firstboot\n") ||
        !strcmp(text, "mode=login\n"))
        return 0;
    return -EINVAL;
}
}
