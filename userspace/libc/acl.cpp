// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <sys/acl.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <errno.h>

struct AclNode {
    tunix_acl_entry entry;
    AclNode* next;
};

struct __tunix_acl {
    AclNode *first, *last, *cursor;
    unsigned count;
};

namespace {
// acl_free() accepts ACL objects, text and qualifier scalars. Only ACL
// objects own subordinate allocations.
struct alignas(uintptr_t) Allocation {
    bool acl;
};

void* allocate(size_t bytes, bool acl = false) {
    if (bytes > SIZE_MAX - sizeof(Allocation)) {
        errno = EOVERFLOW;
        return nullptr;
    }
    auto* block = static_cast<Allocation*>(malloc(sizeof(Allocation) + bytes));
    if (!block)
        return nullptr;
    block->acl = acl;
    return block + 1;
}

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

int compare(const tunix_acl_entry& a, const tunix_acl_entry& b) {
    if (a.tag != b.tag)
        return a.tag < b.tag ? -1 : 1;
    if (a.id != b.id)
        return a.id < b.id ? -1 : 1;
    return 0;
}

bool valid_sorted(const tunix_acl_entry* entries, unsigned count) {
    if (!count)
        return true;
    if (count < 3 || entries[0].tag != ACL_USER_OBJ || entries[count - 1].tag != ACL_OTHER)
        return false;
    bool group = false, mask = false, names = false;
    for (unsigned i = 0; i < count; ++i) {
        const auto& entry = entries[i];
        if (!tag_valid(entry.tag) || entry.permissions > 7 ||
            (named(entry.tag) ? entry.id == UINT32_MAX : entry.id != UINT32_MAX))
            return false;
        if (i && entry.tag == entries[i - 1].tag &&
            (!named(entry.tag) || entry.id == entries[i - 1].id))
            return false;
        group |= entry.tag == ACL_GROUP_OBJ;
        mask |= entry.tag == ACL_MASK;
        names |= named(entry.tag);
    }
    return group && (!names || mask);
}

struct Vector {
    tunix_acl_entry inline_entries[4];
    tunix_acl_entry* entries = inline_entries;
    size_t capacity = sizeof(inline_entries) / sizeof(inline_entries[0]);

    ~Vector() {
        if (entries != inline_entries)
            free(entries);
    }

    bool reserve(size_t count) {
        if (count <= capacity)
            return true;
        auto* grown = static_cast<tunix_acl_entry*>(malloc(count * sizeof(*entries)));
        if (!grown)
            return false;
        if (entries != inline_entries)
            free(entries);
        entries = grown;
        capacity = count;
        return true;
    }

    bool canonical(const __tunix_acl& acl) {
        if (!reserve(acl.count))
            return false;
        unsigned i = 0;
        for (auto* node = acl.first; node; node = node->next)
            entries[i++] = node->entry;
        qsort(entries, acl.count, sizeof(*entries), [](const void* a, const void* b) {
            return compare(*static_cast<const tunix_acl_entry*>(a),
                           *static_cast<const tunix_acl_entry*>(b));
        });
        if (valid_sorted(entries, acl.count))
            return true;
        invalid();
        return false;
    }
};

AclNode* sorted(AclNode* list) {
    if (!list || !list->next)
        return list;
    auto* middle = list;
    for (auto* end = list->next; end && end->next; end = end->next->next)
        middle = middle->next;
    auto* right = middle->next;
    middle->next = nullptr;
    auto* left = sorted(list);
    right = sorted(right);
    AclNode* head = nullptr;
    auto** next = &head;
    while (left && right) {
        auto*& first = compare(left->entry, right->entry) <= 0 ? left : right;
        *next = first;
        next = &first->next;
        first = first->next;
    }
    *next = left ? left : right;
    return head;
}

void sort(__tunix_acl& acl) {
    acl.first = sorted(acl.first);
    acl.last = nullptr;
    acl.cursor = acl.first;
    for (auto* node = acl.first; node; node = node->next)
        acl.last = node;
}

long transfer(bool set, int fd, const char* name, acl_type_t type, const tunix_acl_entry* entries,
              size_t count) {
    return tunix_syscall6(set ? TU_ACL_SET : TU_ACL_GET, fd, reinterpret_cast<uintptr_t>(name),
                          type == ACL_TYPE_DEFAULT ? TU_ACL_DEFAULT : TU_ACL_ACCESS,
                          reinterpret_cast<uintptr_t>(entries), count * sizeof(*entries),
                          TU_ACL_VECTOR);
}

int set(int fd, const char* name, acl_type_t type, acl_t acl) {
    if (!acl || (type != ACL_TYPE_ACCESS && type != ACL_TYPE_DEFAULT))
        return invalid();
    if (acl->count > TU_ACL_VECTOR_MAX) {
        errno = E2BIG;
        return -1;
    }
    Vector buffer;
    if (!buffer.canonical(*acl))
        return -1;
    const auto result = transfer(true, fd, name, type, buffer.entries, acl->count);
    if (result < 0) {
        errno = -result;
        return -1;
    }
    return 0;
}

acl_t get(int fd, const char* name, acl_type_t type) {
    if (type != ACL_TYPE_ACCESS && type != ACL_TYPE_DEFAULT) {
        invalid();
        return nullptr;
    }
    Vector buffer;
    long count;
    for (;;) {
        count = transfer(false, fd, name, type, buffer.entries, buffer.capacity);
        if (count != -ERANGE)
            break;
        const auto size = transfer(false, fd, name, type, nullptr, 0);
        if (size < 0) {
            errno = -size;
            return nullptr;
        }
        if (size > TU_ACL_VECTOR_MAX || buffer.capacity == TU_ACL_VECTOR_MAX) {
            errno = EIO;
            return nullptr;
        }
        // The ACL can change between the size query and copy. Geometric
        // fallback guarantees progress even if the size query sees a shrink.
        size_t next = buffer.capacity * 2;
        if (next < size_t(size))
            next = size;
        if (!buffer.reserve(next > TU_ACL_VECTOR_MAX ? size_t(TU_ACL_VECTOR_MAX) : next))
            return nullptr;
    }
    if (count < 0 || size_t(count) > buffer.capacity) {
        errno = count < 0 ? -count : EIO;
        return nullptr;
    }
    auto acl = acl_init(0);
    if (!acl)
        return nullptr;
    for (long i = 0; i < count; ++i) {
        acl_entry_t entry;
        if (acl_create_entry(&acl, &entry)) {
            acl_free(acl);
            return nullptr;
        }
        *entry = buffer.entries[i];
    }
    return acl;
}
}

extern "C" {
acl_t acl_init(int count) {
    if (count < 0) {
        invalid();
        return nullptr;
    }
    auto* acl = static_cast<acl_t>(allocate(sizeof(__tunix_acl), true));
    if (acl)
        *acl = {};
    return acl;
}

acl_t acl_dup(acl_t acl) {
    if (!acl) {
        invalid();
        return nullptr;
    }
    auto copy = acl_init(0);
    if (!copy)
        return nullptr;
    AclNode* cursor = nullptr;
    for (auto* node = acl->first; node; node = node->next) {
        acl_entry_t entry;
        if (acl_create_entry(&copy, &entry)) {
            acl_free(copy);
            return nullptr;
        }
        *entry = node->entry;
        if (node == acl->cursor)
            cursor = copy->last;
    }
    copy->cursor = cursor;
    return copy;
}

int acl_free(void* pointer) {
    if (!pointer)
        return 0;
    auto* allocation = static_cast<Allocation*>(pointer) - 1;
    if (allocation->acl) {
        auto* node = static_cast<acl_t>(pointer)->first;
        while (node) {
            auto* next = node->next;
            free(node);
            node = next;
        }
    }
    free(allocation);
    return 0;
}

int acl_valid(acl_t acl) {
    if (!acl)
        return invalid();
    Vector buffer;
    return buffer.canonical(*acl) ? 0 : -1;
}

int acl_create_entry(acl_t* acl, acl_entry_t* entry) {
    if (!acl || !*acl || !entry)
        return invalid();
    auto& list = **acl;
    if (list.count == UINT32_MAX) {
        errno = EOVERFLOW;
        return -1;
    }
    auto* node = static_cast<AclNode*>(malloc(sizeof(AclNode)));
    if (!node)
        return -1;
    *node = {{UINT32_MAX, 0, 0}, nullptr};
    if (list.last)
        list.last->next = node;
    else
        list.first = node;
    list.last = node;
    if (!list.cursor)
        list.cursor = node;
    ++list.count;
    *entry = &node->entry;
    return 0;
}

int acl_delete_entry(acl_t acl, acl_entry_t entry) {
    if (!acl || !entry)
        return invalid();
    AclNode* previous = nullptr;
    for (auto* node = acl->first; node; node = node->next) {
        if (&node->entry == entry) {
            if (previous)
                previous->next = node->next;
            else
                acl->first = node->next;
            if (acl->last == node)
                acl->last = previous;
            acl->cursor = acl->first;
            --acl->count;
            free(node);
            return 0;
        }
        previous = node;
    }
    return invalid();
}

int acl_get_entry(acl_t acl, int id, acl_entry_t* entry) {
    if (!acl || !entry || (id != ACL_FIRST_ENTRY && id != ACL_NEXT_ENTRY))
        return invalid();
    if (id == ACL_FIRST_ENTRY)
        acl->cursor = acl->first;
    auto* node = acl->cursor;
    *entry = node ? &node->entry : nullptr;
    if (!node)
        return 0;
    acl->cursor = node->next;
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
    auto* id = static_cast<uint32_t*>(allocate(sizeof(uint32_t)));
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
    for (auto* node = (*acl)->first; node; node = node->next) {
        auto& entry = node->entry;
        if (entry.tag == ACL_MASK)
            mask = &entry;
        if (entry.tag == ACL_GROUP_OBJ || named(entry.tag))
            permissions |= entry.permissions;
    }
    if (!mask && acl_create_entry(acl, &mask))
        return -1;
    *mask = {UINT32_MAX, ACL_MASK, uint16_t(permissions)};
    sort(**acl);
    return acl_valid(*acl);
}

acl_t acl_get_file(const char* name, acl_type_t type) {
    return get(AT_FDCWD, name, type);
}

acl_t acl_get_fd(int fd) {
    return get(fd, nullptr, ACL_TYPE_ACCESS);
}

int acl_set_file(const char* name, acl_type_t type, acl_t acl) {
    return set(AT_FDCWD, name, type, acl);
}

int acl_set_fd(int fd, acl_t acl) {
    return set(fd, nullptr, ACL_TYPE_ACCESS, acl);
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
    if (acl_valid(acl)) {
        acl_free(acl);
        return nullptr;
    }
    sort(*acl);
    return acl;
}

char* acl_to_text(acl_t acl, ssize_t* length) {
    if (!acl) {
        invalid();
        return nullptr;
    }
    Vector buffer;
    if (!buffer.canonical(*acl))
        return nullptr;
    constexpr size_t line_bytes = 40; // Longest tag and decimal 32-bit qualifier.
    size_t capacity;
    if (__builtin_mul_overflow(size_t(acl->count), line_bytes, &capacity) ||
        __builtin_add_overflow(capacity, size_t(1), &capacity)) {
        errno = EOVERFLOW;
        return nullptr;
    }
    auto* text = static_cast<char*>(allocate(capacity));
    if (!text)
        return nullptr;
    size_t used = 0;
    for (unsigned i = 0; i < acl->count; ++i) {
        const auto& e = buffer.entries[i];
        const char* tag = e.tag == ACL_USER_OBJ || e.tag == ACL_USER     ? "user"
                          : e.tag == ACL_GROUP_OBJ || e.tag == ACL_GROUP ? "group"
                          : e.tag == ACL_MASK                            ? "mask"
                                                                         : "other";
        char id[16]{};
        if (named(e.tag))
            snprintf(id, sizeof(id), "%u", e.id);
        const int count = snprintf(text + used, capacity - used, "%s:%s:%c%c%c\n", tag, id,
                                   e.permissions & 4 ? 'r' : '-', e.permissions & 2 ? 'w' : '-',
                                   e.permissions & 1 ? 'x' : '-');
        if (count < 0 || unsigned(count) >= capacity - used) {
            acl_free(text);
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
