// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "password.hpp"
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include <crypt.h>

namespace service::users {
static_assert(Password::maximum_phrase + 1 == CRYPT_MAX_PASSPHRASE_SIZE);

namespace {
bool phrase_valid(const char* phrase) {
    if (strnlen(phrase, Password::maximum_phrase + 1) > Password::maximum_phrase) {
        errno = E2BIG;
        return false;
    }
    return true;
}

bool crypt_character(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' ||
           c == '/';
}
}

Password::Password() {
    scratch_ = calloc(1, sizeof(crypt_data));
}

Password::~Password() {
    if (scratch_) {
        explicit_bzero(scratch_, sizeof(crypt_data));
        free(scratch_);
    }
}

bool Password::admitted(const char* hash) {
    const size_t length = strnlen(hash, maximum_hash);
    if (length == maximum_hash)
        return false;
    if (!strncmp(hash, "$2b$", 4) || !strncmp(hash, "$2y$", 4) || !strncmp(hash, "$2a$", 4)) {
        if (length != 60 || hash[6] != '$' || hash[4] < '0' || hash[4] > '9' || hash[5] < '0' ||
            hash[5] > '9')
            return false;
        const unsigned cost = unsigned(hash[4] - '0') * 10 + unsigned(hash[5] - '0');
        if (cost < 4 || cost > 12)
            return false;
        for (size_t i = 7; i < length; ++i)
            if (!crypt_character(hash[i]))
                return false;
        return true;
    }
    if (!strncmp(hash, "$6$", 3)) {
        const char* salt = hash + 3;
        if (!strncmp(salt, "rounds=", 7)) {
            salt += 7;
            unsigned rounds = 0, digits = 0;
            while (*salt >= '0' && *salt <= '9') {
                if (++digits > 6)
                    return false;
                rounds = rounds * 10 + unsigned(*salt++ - '0');
            }
            if (!digits || rounds < 1000 || rounds > 200000 || *salt++ != '$')
                return false;
        }
        const char* end = strchr(salt, '$');
        if (!end || end == salt || end - salt > 16 || strlen(end + 1) != 86)
            return false;
        for (const char* p = salt; *p; ++p)
            if (p != end && !crypt_character(*p))
                return false;
        return true;
    }
    if (strncmp(hash, "$y$", 3))
        return false;
    const char* end = strchr(hash + 3, '$');
    if (!end || end == hash + 3)
        return false;
    // Compare the encoded work factor to libxcrypt's own generator rather than
    // maintaining a second decoder for its variable-length parameter format.
    char setting[CRYPT_GENSALT_OUTPUT_SIZE];
    const char zero[16]{};
    bool allowed = false;
    for (unsigned cost = 1; cost <= 7; ++cost) {
        if (!crypt_gensalt_rn("$y$", cost, zero, sizeof(zero), setting, sizeof(setting)))
            return false;
        const char* expected_end = strchr(setting + 3, '$');
        if (expected_end && size_t(expected_end - setting) == size_t(end - hash) &&
            !memcmp(setting, hash, size_t(end - hash))) {
            allowed = true;
            break;
        }
    }
    if (!allowed)
        return false;
    const char* salt = end + 1;
    end = strchr(salt, '$');
    if (!end || end == salt || end - salt > 86 || strlen(end + 1) != 43)
        return false;
    for (const char* p = salt; *p; ++p)
        if (p != end && !crypt_character(*p))
            return false;
    return true;
}

int Password::generate(const char* phrase, char (&output)[maximum_hash], unsigned cost) {
    if (!scratch_) {
        errno = ENOMEM;
        return -1;
    }
    if (!phrase_valid(phrase))
        return -1;
    if (cost < 1 || cost > 7) {
        errno = EINVAL;
        return -1;
    }
    char salt[16], setting[CRYPT_GENSALT_OUTPUT_SIZE];
    if (getentropy(salt, sizeof(salt)))
        return -1;
    const bool generated =
        crypt_gensalt_rn("$y$", cost, salt, sizeof(salt), setting, sizeof(setting));
    explicit_bzero(salt, sizeof(salt));
    if (!generated)
        return -1;
    const char* result = crypt_rn(phrase, setting, scratch_, sizeof(crypt_data));
    if (!result) {
        const int error = errno;
        explicit_bzero(scratch_, sizeof(crypt_data));
        errno = error;
        return -1;
    }
    const size_t length = strlen(result);
    if (length >= maximum_hash) {
        explicit_bzero(scratch_, sizeof(crypt_data));
        errno = EOVERFLOW;
        return -1;
    }
    memcpy(output, result, length + 1);
    explicit_bzero(scratch_, sizeof(crypt_data));
    return 0;
}

int Password::verify(const char* phrase, const char* hash) {
    if (!scratch_) {
        errno = ENOMEM;
        return -1;
    }
    if (!phrase_valid(phrase))
        return -1;
    if (!admitted(hash))
        return 0;
    const char* result = crypt_rn(phrase, hash, scratch_, sizeof(crypt_data));
    if (!result) {
        const int error = errno;
        explicit_bzero(scratch_, sizeof(crypt_data));
        errno = error;
        return -1;
    }
    const size_t length = strlen(hash), actual = strlen(result);
    unsigned difference = unsigned(length ^ actual);
    // Hash length/parameters are public. Only the derived bytes need a comparison
    // without a first-differing-byte early exit.
    if (length == actual)
        for (size_t i = 0; i < length; ++i)
            difference |= static_cast<unsigned char>(hash[i] ^ result[i]);
    explicit_bzero(scratch_, sizeof(crypt_data));
    return difference == 0;
}
}
