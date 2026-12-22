// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

// Produce ZIP and tar inputs inside the guest. The backend browses these
// in place and never extracts them to the filesystem.
#include <archive.h>
#include <archive_entry.h>
#include <glib.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void checked(struct archive* a, int result) {
    if (result != ARCHIVE_OK) {
        fprintf(stderr, "GVfs failure preparing archive: %s\n", archive_error_string(a));
        exit(1);
    }
}

static void member(struct archive* a, const char* name, const char* contents) {
    struct archive_entry* entry = archive_entry_new();
    archive_entry_set_pathname(entry, name);
    archive_entry_set_filetype(entry, contents ? AE_IFREG : AE_IFLNK);
    if (!contents)
        archive_entry_set_symlink(entry, "/etc/passwd");
    archive_entry_set_perm(entry, 0644);
    size_t bytes = contents ? strlen(contents) : 0;
    archive_entry_set_size(entry, bytes);
    checked(a, archive_write_header(a, entry));
    if (contents && archive_write_data(a, contents, bytes) != (la_ssize_t)bytes)
        checked(a, ARCHIVE_FATAL);
    archive_entry_free(entry);
}

static void indexed_archive(const char* path, gboolean zip, const char* bulk) {
    struct archive* a = archive_write_new();
    checked(a, zip ? archive_write_set_format_zip(a) : archive_write_set_format_7zip(a));
    checked(a, archive_write_open_filename(a, path));
    member(a, "nested/document.txt", "zipped");
    member(a, "empty", "");
    member(a, "bulk", bulk);
    checked(a, archive_write_close(a));
    archive_write_free(a);
}

void prepare_archives(void) {
    // Span multiple archive and IPC buffers. Leave a partial final read.
    const size_t bytes = 1024 * 1024 + 17;
    g_autofree char* bulk = g_malloc(bytes + 1);
    g_autoptr(GRand) generator = g_rand_new_with_seed(1234);
    for (size_t i = 0; i < bytes; ++i)
        bulk[i] = (char)g_rand_int_range(generator, 32, 127);
    bulk[bytes] = '\0';
    if (!g_file_set_contents("payload", bulk, bytes, NULL))
        exit(1);
    indexed_archive("sample.zip", TRUE, bulk);
    indexed_archive("sample.7z", FALSE, bulk);

    struct archive* a = archive_write_new();
    checked(a, archive_write_set_format_pax_restricted(a));
    checked(a, archive_write_open_filename(a, "edge.tar"));
    member(a, "nested//./sample", "first");
    member(a, "./nested/sample", "duplicate");
    member(a, "../outside", "bad");
    member(a, "absent/../../outside", "bad");
    member(a, "/absolute", "bad");
    member(a, "link", NULL);
    member(a, "link/hidden", "bad");
    // PAX permits nested names that exceed a local VFS pathname. Exercise
    // non-recursive index construction and teardown without unpacking them.
    GString* deep = g_string_new("deep/");
    for (unsigned i = 0; i < 4096; ++i)
        g_string_append(deep, "d/");
    member(a, deep->str, "payload");
    g_string_free(deep, TRUE);
    checked(a, archive_write_close(a));
    archive_write_free(a);
}
