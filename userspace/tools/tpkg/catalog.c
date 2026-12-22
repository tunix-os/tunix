// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "catalog.h"
#include "transaction.h"

#include <curl/curl.h>
#include <errno.h>
#include <fcntl.h>
#include <openssl/pem.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

struct transfer {
    FILE* output;
    uint64_t remaining;
};

static size_t accept_data(char* data, size_t size, size_t count, void* opaque) {
    struct transfer* request = opaque;
    if (size && count > request->remaining / size)
        return 0;
    size_t written = fwrite(data, size, count, request->output);
    request->remaining -= written * size;
    return written * size;
}

static FILE* fetch(const char* source, const char* member, uint64_t limit) {
    char path[4096];
    if (snprintf(path, sizeof(path), "%s/%s", source, member) >= (int)sizeof(path))
        fail("repository location too long");
    FILE* temp = tmpfile();
    io_check(temp != NULL, "create private download file");
    struct transfer download = {temp, limit};
    if (!strncmp(source, "https://", 8)) {
        CURL* client = curl_easy_init();
        if (!client)
            fail("initialize HTTPS transport");
        curl_easy_setopt(client, CURLOPT_URL, path);
        curl_easy_setopt(client, CURLOPT_PROTOCOLS_STR, "https");
        curl_easy_setopt(client, CURLOPT_FAILONERROR, 1L);
        curl_easy_setopt(client, CURLOPT_CONNECTTIMEOUT, 15L);
        curl_easy_setopt(client, CURLOPT_TIMEOUT, 600L);
        curl_easy_setopt(client, CURLOPT_WRITEFUNCTION, accept_data);
        curl_easy_setopt(client, CURLOPT_WRITEDATA, &download);
        CURLcode result = curl_easy_perform(client);
        curl_easy_cleanup(client);
        if (result != CURLE_OK)
            fail(curl_easy_strerror(result));
    } else {
        int fd = open(path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
        struct stat status;
        io_check(fd >= 0 && !fstat(fd, &status) && S_ISREG(status.st_mode),
                 "open local repository member");
        char buffer[32768];
        ssize_t count;
        while ((count = read(fd, buffer, sizeof(buffer))) > 0)
            if (accept_data(buffer, 1, (size_t)count, &download) != (size_t)count)
                fail("repository member exceeds its length bound or cannot be staged");
        io_check(!count && !close(fd), "read local repository member");
    }
    io_check(!fflush(temp) && !fseeko(temp, 0, SEEK_SET), "rewind repository member");
    return temp;
}

char* catalog_read(const char* source, const char* key, unsigned char publisher[32]) {
    FILE* catalog = fetch(source, "catalog.json", TPKG_MAX_JSON);
    FILE* signature = fetch(source, "catalog.sig", 64);
    struct stat status;
    io_check(!fstat(fileno(catalog), &status) && status.st_size > 0, "inspect signed catalog");
    size_t size = (size_t)status.st_size;
    char* data = malloc(size + 1);
    if (!data)
        fail("allocate catalog");
    unsigned char sig[64];
    if (fread(data, 1, size, catalog) != size ||
        fread(sig, 1, sizeof(sig), signature) != sizeof(sig) || memchr(data, 0, size))
        fail("invalid signed catalog bytes");
    data[size] = 0;
    fclose(catalog);
    fclose(signature);
    FILE* pem = fopen(key, "r");
    io_check(pem != NULL, "open repository trust key");
    EVP_PKEY* pub = PEM_read_PUBKEY(pem, NULL, NULL, NULL);
    fclose(pem);
    EVP_MD_CTX* ctx = EVP_MD_CTX_new();
    if (!pub || !EVP_PKEY_is_a(pub, "ED25519") || !ctx ||
        EVP_DigestVerifyInit(ctx, NULL, NULL, NULL, pub) != 1 ||
        EVP_DigestVerify(ctx, sig, sizeof(sig), (unsigned char*)data, size) != 1)
        fail("repository catalog signature verification failed");
    size_t key_bytes = 32;
    if (EVP_PKEY_get_raw_public_key(pub, publisher, &key_bytes) != 1 || key_bytes != 32)
        fail("cannot identify authenticated repository signer");
    EVP_MD_CTX_free(ctx);
    EVP_PKEY_free(pub);
    return data;
}

FILE* catalog_archive(const char* source, const char* hash, uint64_t length) {
    if (strlen(hash) != 64 || strspn(hash, "0123456789abcdef") != 64 || !length ||
        length > UINT64_C(16) * 1024 * 1024 * 1024)
        fail("invalid repository archive digest or size");
    char member[80];
    snprintf(member, sizeof(member), "objects/%s.tpkg", hash);
    FILE* file = fetch(source, member, length);
    struct stat status;
    char actual[65];
    io_check(!fstat(fileno(file), &status), "inspect downloaded package");
    if ((uint64_t)status.st_size != length)
        fail("repository archive length mismatch");
    hash_fd(fileno(file), actual);
    if (strcmp(hash, actual))
        fail("repository archive digest mismatch");
    return file;
}
