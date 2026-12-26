// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <tunix/elf_properties.hpp>
#include <tunix/image_layout.hpp>
#include <tunix/linux_dependencies.hpp>
#include <tunix/linux_runtime.h>
#include <unistd.h>
extern "C" {
#include "transaction.h"
}

namespace {
struct Statement {
    sqlite3_stmt* stmt;

    operator sqlite3_stmt*() const {
        return stmt;
    }

    ~Statement() {
        finish(stmt);
    }
};
}

// This path is selected only by the package reader, for files beneath the
// private Linux root. A candidate must be a non-executable DSO, and importing
// its bytes can never publish a qualification or create a native provider.
extern "C" int tpkg_linux_image(sqlite3* db, int fd, const char* path, mode_t mode,
                                const char* metadata) {
    using namespace tunix::loader;
    struct stat status{};
    if (fstat(fd, &status) || status.st_size < 0 || (mode & 0022))
        return false;
    const auto bytes = size_t(status.st_size);
    auto read = [&](uint64_t at, void* dst, size_t n) {
        return at <= bytes && n <= bytes - at && pread(fd, dst, n, at) == ssize_t(n);
    };
    Elf header{};
    if (bytes < 4)
        return !*metadata && !(mode & 0111);
    if (!read(0, &header, 4))
        return false;
    if (memcmp(&header, "\177ELF", 4))
        return !*metadata && !(mode & 0111);
    if (!*metadata)
        return false;
    Statement manifest{
        statement(db, "SELECT json_extract(?1,'$.role'),json_extract(?1,'$.interpreter'),"
                      " json_extract(?1,'$.isa_needed'),json_extract(?1,'$.x86_feature_1'),"
                      " json_extract(?1,'$.shstk'),json_type(?1,'$.links')='array'")};
    bind_text(manifest, 1, metadata);
    if (!row(manifest) || !sqlite3_column_int(manifest, 5))
        return false;
    const char* role = column(manifest, 0);
    const bool candidate = !strcmp(role, "candidate");
    const auto use = !strcmp(role, "program")       ? LinuxUse::program
                     : !strcmp(role, "interpreter") ? LinuxUse::interpreter
                                                    : LinuxUse::library;
    const bool interpreter = !strcmp(path, TU_LINUX_RUNTIME "/lib64/ld-linux-x86-64.so.2");
    if ((use == LinuxUse::library && !candidate && strcmp(role, "library")) ||
        (use == LinuxUse::interpreter) != interpreter ||
        (use != LinuxUse::library) != bool(mode & 0111) || !read(0, &header, sizeof(header)))
        return false;
    const auto type = header.type;
    if (type != 2 && type != 3)
        return false;
    header.type = 3; // Only for the ET_DYN geometry helper, as in lxqualify.
    if (!image_header(header, bytes))
        return false;
    const size_t size = header.phnum * sizeof(Phdr);
    auto* ph = static_cast<Phdr*>(malloc(size));
    ImageLayout layout;
    tunix::elf::X86Features features;
    const bool valid =
        ph && read(header.phoff, ph, size) && image_layout(header, ph, bytes, layout) &&
        tunix::elf::x86_features(read, bytes, header.phoff, header.phnum, sizeof(Phdr), features) &&
        features.shadow_stack() != candidate &&
        linux_isa(features.isa_needed, __tunix_cpu_features);
    header.type = type;
    bool ok = valid && linux_object(header, ph, use, read);
    if (ok) {
        bool interp = false;
        for (unsigned i = 0; i < header.phnum; ++i)
            interp |= ph[i].type == 3;
        ok = !strcmp(column(manifest, 1), interp ? linux_interpreter : "") &&
             sqlite3_column_type(manifest, 2) == SQLITE_INTEGER &&
             sqlite3_column_int64(manifest, 2) == features.isa_needed &&
             (features.present ? sqlite3_column_type(manifest, 3) == SQLITE_INTEGER &&
                                     sqlite3_column_int64(manifest, 3) == features.bits
                               : sqlite3_column_type(manifest, 3) == SQLITE_NULL) &&
             !strcmp(column(manifest, 4), candidate ? "unmarked" : "declared");
    }
    if (ok) {
        // The exact same walker produced the solver input. Recheck both ends
        // of every dependency against the staged bytes before publication.
        Statement links{statement(
            db, "SELECT json_extract(value,'$[0]'),"
                "json_extract(value,'$[1]'),json_extract(value,'$[2]'),json_array_length(value)"
                " FROM json_each(?,'$.links') ORDER BY key")};
        bind_text(links, 1, metadata);
        ok = linux_dependencies(
                 header, ph, read,
                 [&](const char* action, const char* provider, const char* version) {
                     if (!strcmp(action, "provide") &&
                         (use == LinuxUse::program || strcmp(strrchr(path, '/') + 1, provider)))
                         return false;
                     return row(links) && sqlite3_column_int(links, 3) == 3 &&
                            sqlite3_column_type(links, 0) == SQLITE_TEXT &&
                            sqlite3_column_type(links, 1) == SQLITE_TEXT &&
                            sqlite3_column_type(links, 2) == SQLITE_TEXT &&
                            !strcmp(column(links, 0), action) &&
                            !strcmp(column(links, 1), provider) &&
                            !strcmp(column(links, 2), version);
                 }) &&
             !row(links);
    }
    free(ph);
    return ok;
}
