#include <sys/acl.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <errno.h>

struct __tunix_acl {
    tunix_acl wire{};
    unsigned cursor = 0;
};

namespace {
int invalid() {
    errno = EINVAL;
    return -1;
}

bool named(unsigned tag) {
    return tag == ACL_USER || tag == ACL_GROUP;
}

bool tag_valid(unsigned tag) {
    return tag == ACL_USER_OBJ || named(tag) || tag == ACL_GROUP_OBJ || tag == ACL_MASK ||
           tag == ACL_OTHER;
}

void sort(tunix_acl& wire) {
    for (unsigned i = 1; i < wire.count; ++i) {
        auto entry = wire.entries[i];
        unsigned j = i;
        while (j && (entry.tag < wire.entries[j - 1].tag ||
                     (entry.tag == wire.entries[j - 1].tag && entry.id < wire.entries[j - 1].id))) {
            wire.entries[j] = wire.entries[j - 1];
            --j;
        }
        wire.entries[j] = entry;
    }
}

bool valid(tunix_acl wire) {
    if (!wire.count)
        return true;
    if (wire.count < 3 || wire.count > TU_ACL_MAX || wire.reserved)
        return false;
    sort(wire);
    if (wire.entries[0].tag != ACL_USER_OBJ || wire.entries[wire.count - 1].tag != ACL_OTHER)
        return false;
    bool group = false, mask = false, names = false;
    for (unsigned i = 0; i < wire.count; ++i) {
        const auto& e = wire.entries[i];
        if (!tag_valid(e.tag) || e.permissions > 7 ||
            (named(e.tag) ? e.id == UINT32_MAX : e.id != UINT32_MAX))
            return false;
        if (i && e.tag == wire.entries[i - 1].tag &&
            (!named(e.tag) || e.id == wire.entries[i - 1].id))
            return false;
        group |= e.tag == ACL_GROUP_OBJ;
        mask |= e.tag == ACL_MASK;
        names |= named(e.tag);
    }
    return group && (!names || mask);
}

int transfer(bool set, int fd, const char* name, acl_type_t type, acl_t object) {
    if (!object || (type != ACL_TYPE_ACCESS && type != ACL_TYPE_DEFAULT))
        return invalid();
    tunix_acl wire = object->wire;
    if (set) {
        if (!valid(wire))
            return invalid();
        sort(wire);
    }
    const auto result =
        tunix_syscall6(set ? TU_ACL_SET : TU_ACL_GET, fd, reinterpret_cast<uintptr_t>(name),
                       type == ACL_TYPE_DEFAULT ? TU_ACL_DEFAULT : TU_ACL_ACCESS,
                       reinterpret_cast<uintptr_t>(&wire), sizeof(wire), 0);
    if (result < 0) {
        errno = -result;
        return -1;
    }
    if (!set)
        object->wire = wire;
    return 0;
}
}

extern "C" {
acl_t acl_init(int count) {
    if (count < 0 || count > TU_ACL_MAX) {
        invalid();
        return nullptr;
    }
    return static_cast<acl_t>(calloc(1, sizeof(__tunix_acl)));
}

acl_t acl_dup(acl_t acl) {
    if (!acl) {
        invalid();
        return nullptr;
    }
    auto copy = acl_init(acl->wire.count);
    if (copy)
        *copy = *acl;
    return copy;
}

int acl_free(void* pointer) {
    free(pointer);
    return 0;
}

int acl_valid(acl_t acl) {
    return acl && valid(acl->wire) ? 0 : invalid();
}

int acl_create_entry(acl_t* acl, acl_entry_t* entry) {
    if (!acl || !*acl || !entry)
        return invalid();
    auto& wire = (*acl)->wire;
    if (wire.count == TU_ACL_MAX) {
        errno = ENOSPC;
        return -1;
    }
    *entry = &wire.entries[wire.count++];
    **entry = {UINT32_MAX, 0, 0};
    return 0;
}

int acl_delete_entry(acl_t acl, acl_entry_t entry) {
    if (!acl)
        return invalid();
    for (unsigned i = 0; i < acl->wire.count; ++i)
        if (&acl->wire.entries[i] == entry) {
            for (unsigned j = i + 1; j < acl->wire.count; ++j)
                acl->wire.entries[j - 1] = acl->wire.entries[j];
            --acl->wire.count;
            acl->cursor = 0;
            return 0;
        }
    return invalid();
}

int acl_get_entry(acl_t acl, int id, acl_entry_t* entry) {
    if (!acl || !entry || (id != ACL_FIRST_ENTRY && id != ACL_NEXT_ENTRY))
        return invalid();
    if (id == ACL_FIRST_ENTRY)
        acl->cursor = 0;
    if (acl->cursor == acl->wire.count) {
        *entry = nullptr;
        return 0;
    }
    *entry = &acl->wire.entries[acl->cursor++];
    return 1;
}

int acl_get_tag_type(acl_entry_t entry, acl_tag_t* tag) {
    if (!entry || !tag)
        return invalid();
    *tag = entry->tag;
    return 0;
}

int acl_set_tag_type(acl_entry_t entry, acl_tag_t tag) {
    if (!entry || !tag_valid(tag))
        return invalid();
    entry->tag = tag;
    if (!named(tag))
        entry->id = UINT32_MAX;
    return 0;
}

void* acl_get_qualifier(acl_entry_t entry) {
    if (!entry || !named(entry->tag)) {
        invalid();
        return nullptr;
    }
    auto* id = static_cast<uint32_t*>(malloc(sizeof(uint32_t)));
    if (id)
        *id = entry->id;
    return id;
}

int acl_set_qualifier(acl_entry_t entry, const void* id) {
    if (!entry || !id || !named(entry->tag) || *static_cast<const uint32_t*>(id) == UINT32_MAX)
        return invalid();
    entry->id = *static_cast<const uint32_t*>(id);
    return 0;
}

int acl_get_permset(acl_entry_t entry, acl_permset_t* set) {
    if (!entry || !set)
        return invalid();
    *set = &entry->permissions;
    return 0;
}

int acl_set_permset(acl_entry_t entry, acl_permset_t set) {
    if (!entry || !set || *set > 7)
        return invalid();
    entry->permissions = *set;
    return 0;
}

int acl_clear_perms(acl_permset_t set) {
    if (!set)
        return invalid();
    *set = 0;
    return 0;
}

int acl_add_perm(acl_permset_t set, acl_perm_t p) {
    if (!set || (p != 1 && p != 2 && p != 4))
        return invalid();
    *set |= p;
    return 0;
}

int acl_delete_perm(acl_permset_t set, acl_perm_t p) {
    if (!set || (p != 1 && p != 2 && p != 4))
        return invalid();
    *set &= ~p;
    return 0;
}

int acl_get_perm(acl_permset_t set, acl_perm_t p) {
    if (!set || (p != 1 && p != 2 && p != 4))
        return invalid();
    return !!(*set & p);
}

int acl_calc_mask(acl_t* acl) {
    if (!acl || !*acl)
        return invalid();
    acl_entry_t mask = nullptr;
    unsigned permissions = 0;
    for (unsigned i = 0; i < (*acl)->wire.count; ++i) {
        auto& e = (*acl)->wire.entries[i];
        if (e.tag == ACL_MASK)
            mask = &e;
        if (e.tag == ACL_GROUP_OBJ || named(e.tag))
            permissions |= e.permissions;
    }
    if (!mask && acl_create_entry(acl, &mask))
        return -1;
    mask->tag = ACL_MASK;
    mask->id = UINT32_MAX;
    mask->permissions = permissions;
    sort((*acl)->wire);
    return acl_valid(*acl);
}

acl_t acl_get_file(const char* name, acl_type_t type) {
    auto acl = acl_init(0);
    if (acl && transfer(false, AT_FDCWD, name, type, acl)) {
        acl_free(acl);
        return nullptr;
    }
    return acl;
}

acl_t acl_get_fd(int fd) {
    auto acl = acl_init(0);
    if (acl && transfer(false, fd, nullptr, ACL_TYPE_ACCESS, acl)) {
        acl_free(acl);
        return nullptr;
    }
    return acl;
}

int acl_set_file(const char* name, acl_type_t type, acl_t acl) {
    return transfer(true, AT_FDCWD, name, type, acl);
}

int acl_set_fd(int fd, acl_t acl) {
    return transfer(true, fd, nullptr, ACL_TYPE_ACCESS, acl);
}

int acl_delete_def_file(const char* name) {
    __tunix_acl empty{};
    return acl_set_file(name, ACL_TYPE_DEFAULT, &empty);
}

acl_t acl_from_text(const char* text) {
    if (!text) {
        invalid();
        return nullptr;
    }
    auto acl = acl_init(0);
    if (!acl)
        return nullptr;
    auto bad = [&]() -> acl_t {
        acl_free(acl);
        invalid();
        return nullptr;
    };
    while (*text) {
        while (*text == ' ' || *text == '\t' || *text == '\n' || *text == ',')
            ++text;
        if (*text == '#') {
            while (*text && *text != '\n')
                ++text;
            continue;
        }
        if (!*text)
            break;
        const char* tag = text;
        while (*text && *text != ':')
            ++text;
        if (!*text)
            return bad();
        const size_t length = text - tag;
        ++text;
        unsigned kind;
        if ((length == 1 && *tag == 'u') || (length == 4 && !memcmp(tag, "user", 4)))
            kind = ACL_USER_OBJ;
        else if ((length == 1 && *tag == 'g') || (length == 5 && !memcmp(tag, "group", 5)))
            kind = ACL_GROUP_OBJ;
        else if ((length == 1 && *tag == 'm') || (length == 4 && !memcmp(tag, "mask", 4)))
            kind = ACL_MASK;
        else if ((length == 1 && *tag == 'o') || (length == 5 && !memcmp(tag, "other", 5)))
            kind = ACL_OTHER;
        else
            return bad();
        uint32_t id = UINT32_MAX;
        if (*text != ':') {
            if (kind != ACL_USER_OBJ && kind != ACL_GROUP_OBJ)
                return bad();
            uint64_t value = 0;
            const char* start = text;
            while (*text >= '0' && *text <= '9') {
                value = value * 10 + unsigned(*text++ - '0');
                if (value >= UINT32_MAX)
                    return bad();
            }
            if (start == text)
                return bad();
            id = value;
            kind = kind == ACL_USER_OBJ ? ACL_USER : ACL_GROUP;
        }
        if (*text++ != ':')
            return bad();
        unsigned permissions = 0;
        for (unsigned i = 0; i < 3; ++i) {
            if (*text == "rwx"[i])
                permissions |= 4 >> i;
            else if (*text != '-')
                return bad();
            ++text;
        }
        if (*text && *text != '\n' && *text != ',' && *text != ' ' && *text != '\t' && *text != '#')
            return bad();
        acl_entry_t entry;
        if (acl_create_entry(&acl, &entry)) {
            acl_free(acl);
            return nullptr;
        }
        *entry = {id, uint16_t(kind), uint16_t(permissions)};
    }
    if (!valid(acl->wire))
        return bad();
    sort(acl->wire);
    return acl;
}

char* acl_to_text(acl_t acl, ssize_t* length) {
    if (acl_valid(acl))
        return nullptr;
    auto* text = static_cast<char*>(malloc(TU_ACL_MAX * 40 + 1));
    if (!text)
        return nullptr;
    auto wire = acl->wire;
    sort(wire);
    size_t used = 0;
    for (unsigned i = 0; i < wire.count; ++i) {
        const auto& e = wire.entries[i];
        const char* tag = e.tag == ACL_USER_OBJ || e.tag == ACL_USER     ? "user"
                          : e.tag == ACL_GROUP_OBJ || e.tag == ACL_GROUP ? "group"
                          : e.tag == ACL_MASK                            ? "mask"
                                                                         : "other";
        char id[16]{};
        if (named(e.tag))
            snprintf(id, sizeof(id), "%u", e.id);
        const int count = snprintf(text + used, TU_ACL_MAX * 40 + 1 - used, "%s:%s:%c%c%c\n", tag,
                                   id, e.permissions & 4 ? 'r' : '-', e.permissions & 2 ? 'w' : '-',
                                   e.permissions & 1 ? 'x' : '-');
        if (count < 0 || unsigned(count) >= TU_ACL_MAX * 40 + 1 - used) {
            free(text);
            errno = EOVERFLOW;
            return nullptr;
        }
        used += unsigned(count);
    }
    text[used] = 0;
    if (length)
        *length = ssize_t(used);
    return text;
}
}
