// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <openssl/evp.h>
#include <openssl/rand.h>
#include <openssl/ssl.h>
#include <curl/curl.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <stdint.h>
#include <errno.h>
#include <time.h>
#include <unistd.h>
#include <sys/wait.h>

/* Execute the real shared libraries, including concurrent native pthread use.
 * Network certificate/hostname checks live in the host-driven HTTPS fixture. */
static unsigned failures;
#define CHECK(c)                                                                                   \
    do {                                                                                           \
        if (!(c)) {                                                                                \
            fprintf(stderr, "Wave6 failure line=%d: %s\n", __LINE__, #c);                          \
            exit(1);                                                                               \
        }                                                                                          \
    } while (0)

static void* worker(void* unused) {
    unsigned char digest[32], random[32];
    unsigned size = 0;
    static const unsigned char sha256_abc[32] = {0xba, 0x78, 0x16, 0xbf, 0x8f, 0x01, 0xcf, 0xea,
                                                 0x41, 0x41, 0x40, 0xde, 0x5d, 0xae, 0x22, 0x23,
                                                 0xb0, 0x03, 0x61, 0xa3, 0x96, 0x17, 0x7a, 0x9c,
                                                 0xb4, 0x10, 0xff, 0x61, 0xf2, 0x00, 0x15, 0xad};
    (void)unused;
    for (unsigned i = 0; i < 100; ++i) {
        if (!EVP_Digest("abc", 3, digest, &size, EVP_sha256(), NULL) || size != 32 ||
            memcmp(digest, sha256_abc, 32) || RAND_bytes(random, sizeof(random)) != 1)
            __atomic_add_fetch(&failures, 1, __ATOMIC_RELAXED);
    }
    return NULL;
}

int main(int argc, char** argv) {
    if (argc > 2 && !strcmp(argv[1], "--time")) {
        /* Whole-command wall time includes loader/exec costs for the Wget CLI. */
        struct timespec start, end;
        CHECK(!clock_gettime(CLOCK_MONOTONIC, &start));
        pid_t child = fork();
        CHECK(child >= 0);
        if (!child) {
            execv(argv[2], argv + 2);
            perror("benchmark exec");
            _exit(127);
        }
        int status;
        pid_t collected;
        do {
            collected = waitpid(child, &status, 0);
        } while (collected < 0 && errno == EINTR);
        CHECK(collected == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
        CHECK(!clock_gettime(CLOCK_MONOTONIC, &end));
        int64_t elapsed =
            (end.tv_sec - start.tv_sec) * INT64_C(1000000000) + end.tv_nsec - start.tv_nsec;
        CHECK(elapsed > 0);
        printf("Wave6 elapsed_ns=%llu\n", (unsigned long long)elapsed);
        return 0;
    }
    /* NIST AES-128-GCM zero-key/IV vector, including authenticated decryption. */
    const unsigned char expected[16] = {0x03, 0x88, 0xda, 0xce, 0x60, 0xb6, 0xa3, 0x92,
                                        0xf3, 0x28, 0xc2, 0xb9, 0x71, 0xb2, 0xfe, 0x78};
    const unsigned char expected_tag[16] = {0xab, 0x6e, 0x47, 0xd4, 0x2c, 0xec, 0x13, 0xbd,
                                            0xf5, 0x3a, 0x67, 0xb2, 0x12, 0x57, 0xbd, 0xdf};
    unsigned char key[16] = {0}, iv[12] = {0}, plain[16] = {0}, cipher[32], tag[16], recovered[32];
    int size, tail;
    EVP_CIPHER_CTX* cipher_ctx = EVP_CIPHER_CTX_new();
    CHECK(cipher_ctx);
    CHECK(EVP_EncryptInit_ex(cipher_ctx, EVP_aes_128_gcm(), NULL, key, iv));
    CHECK(EVP_EncryptUpdate(cipher_ctx, cipher, &size, plain, sizeof(plain)) && size == 16);
    CHECK(EVP_EncryptFinal_ex(cipher_ctx, cipher + size, &tail) && tail == 0);
    CHECK(EVP_CIPHER_CTX_ctrl(cipher_ctx, EVP_CTRL_GCM_GET_TAG, 16, tag));
    CHECK(!memcmp(cipher, expected, 16) && !memcmp(tag, expected_tag, 16));
    CHECK(EVP_DecryptInit_ex(cipher_ctx, EVP_aes_128_gcm(), NULL, key, iv));
    CHECK(EVP_DecryptUpdate(cipher_ctx, recovered, &size, cipher, 16));
    CHECK(EVP_CIPHER_CTX_ctrl(cipher_ctx, EVP_CTRL_GCM_SET_TAG, 16, tag));
    CHECK(EVP_DecryptFinal_ex(cipher_ctx, recovered + size, &tail));
    CHECK(!memcmp(recovered, plain, 16));
    tag[0] ^= 1;
    CHECK(EVP_DecryptInit_ex(cipher_ctx, EVP_aes_128_gcm(), NULL, key, iv));
    CHECK(EVP_DecryptUpdate(cipher_ctx, recovered, &size, cipher, 16));
    CHECK(EVP_CIPHER_CTX_ctrl(cipher_ctx, EVP_CTRL_GCM_SET_TAG, 16, tag));
    CHECK(EVP_DecryptFinal_ex(cipher_ctx, recovered + size, &tail) == 0);
    EVP_CIPHER_CTX_free(cipher_ctx);
    pthread_t threads[4];
    CHECK(OPENSSL_init_ssl(0, NULL));
    CHECK(RAND_status());
    CHECK(curl_global_init(CURL_GLOBAL_DEFAULT) == CURLE_OK);
    CHECK(curl_version_info(CURLVERSION_NOW)->features & CURL_VERSION_SSL);
    CHECK(curl_version_info(CURLVERSION_NOW)->features & CURL_VERSION_IPV6);
    CHECK(curl_version_info(CURLVERSION_NOW)->features & CURL_VERSION_HTTP2);
    for (unsigned i = 0; i < 4; ++i)
        CHECK(!pthread_create(&threads[i], NULL, worker, NULL));
    for (unsigned i = 0; i < 4; ++i)
        CHECK(!pthread_join(threads[i], NULL));
    CHECK(!failures);
    SSL_CTX* ctx = SSL_CTX_new(TLS_client_method());
    CHECK(ctx && SSL_CTX_set_default_verify_paths(ctx));
    SSL_CTX_free(ctx);
    printf("Wave6 crypto/TLS/native pthread suite passed: %s; %s\n",
           OpenSSL_version(OPENSSL_VERSION), curl_version());
    curl_global_cleanup();
    return 0;
}
