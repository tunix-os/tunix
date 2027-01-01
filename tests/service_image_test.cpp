// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/service_image.hpp>
#include <monocypher-ed25519.h>
#include <array>
#include <cassert>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

using kernel::service_image::Error;
using kernel::service_image::Role;
using kernel::service_image::verify;

std::vector<uint8_t> read(const char* path) {
    std::ifstream stream(path, std::ios::binary);
    assert(stream);
    return {std::istreambuf_iterator<char>(stream), {}};
}

std::vector<uint8_t> hex(const char* text) {
    assert(strlen(text) % 2 == 0);
    std::vector<uint8_t> result;
    while (*text) {
        unsigned byte;
        assert(sscanf(text, "%2x", &byte) == 1);
        result.push_back(byte);
        text += 2;
    }
    return result;
}

void primitives() {
    // RFC 8032 section 7.1: independent PureEd25519 known answers.
    struct Vector {
        const char *key, *message, *signature;
    };

    const Vector vectors[] = {
        {"d75a980182b10ab7d54bfed3c964073a0ee172f3daa62325af021a68f707511a", "",
         "e5564300c360ac729086e2cc806e828a84877f1eb8e5d974d873e06522490155"
         "5fb8821590a33bacc61e39701cf9b46bd25bf5f0595bbe24655141438e7a100b"},
        {"3d4017c3e843895a92b70aa74d1b7ebc9c982ccf2ec4968cc0cd55f12af4660c", "72",
         "92a009a9f0d4cab8720e820b5f642540a2b27b5416503f8fb3762223ebdb69da"
         "085ac1e43e15996e458f3613d0f11d8c387b2eaeb4302aeeb00d291612bb0c00"},
        {"fc51cd8e6218a1a38da47ed00230f0580816ed13ba3303ac5deb911548908025", "af82",
         "6291d657deec24024827e69c3abe01a30ce548a284743a445e3680d7db5ac3ac"
         "18ff9b538d16f290ae67f760984dc6594a7c15e9716ed28dc027beceea1ec40a"},
    };
    for (const auto& v : vectors) {
        auto key = hex(v.key), message = hex(v.message), signature = hex(v.signature);
        assert(key.size() == 32 && signature.size() == 64);
        assert(!crypto_ed25519_check(signature.data(), key.data(), message.data(), message.size()));
        signature[63] |= 128; // Noncanonical scalar cannot authorize the same message.
        assert(crypto_ed25519_check(signature.data(), key.data(), message.data(), message.size()));
    }
    uint8_t digest[64];
    crypto_sha512(digest, reinterpret_cast<const uint8_t*>("abc"), 3);
    const auto expected = hex("ddaf35a193617abacc417349ae20413112e6fa4e89a97ea20a9eeee64b55d39a"
                              "2192992a274fc1a836ba3c23a3feebbd454d4423643ce80e2a9ac94fa54ca49f");
    assert(std::equal(expected.begin(), expected.end(), digest));
}

int main(int argc, char** argv) {
    if (argc == 3 && std::string(argv[1]) == "hash") {
        const auto input = read(argv[2]);
        uint8_t digest[64];
        crypto_sha512(digest, input.data(), input.size());
        for (const auto byte : digest) {
            printf("%02x", byte);
        }
        puts("");
        return 0;
    }
    assert(argc == 4 || argc == 5);

    static constexpr struct {
        const char* name;
        Role role;
    } roles[]{
        {"nic", Role::nic_driver},
        {"terminal", Role::terminal},
        {"input", Role::input},
        {"compatibility", Role::compatibility},
        {"stream", Role::stream},
        {"network", Role::network},
        {"user", Role::users},
        {"storage", Role::storage},
        {"gpu", Role::gpu_driver},
        {"display-policy", Role::display_policy},
        {"device-policy", Role::device_policy},
        {"audio", Role::audio},
        {"audio-driver", Role::audio_driver},
        {"usb-audio", Role::usb_audio_driver},
        {"doh", Role::dns_https},
    };

    Role expected = argc == 4 ? Role::init : Role::none;
    if (argc == 5)
        for (const auto& entry : roles)
            if (!strcmp(argv[4], entry.name))
                expected = entry.role;
    assert(expected != Role::none);
    primitives();
    auto image = read(argv[1]), record = read(argv[2]), trust = read(argv[3]);
    assert(record.size() == 224 && trust.size() == 64);
    const auto check = [&] {
        return verify(image.data(), image.size(), record.data(), record.size(), trust.data(),
                      trust.size(), expected);
    };
    assert(check() == Error::none);
    // Every byte of the signed record is meaningful or constrained to zero.
    for (size_t i = 0; i < record.size(); ++i) {
        record[i] ^= 1;
        assert(check() != Error::none);
        record[i] ^= 1;
    }
    for (size_t i = 0; i < trust.size(); ++i) {
        trust[i] ^= 1;
        assert(check() != Error::none);
        trust[i] ^= 1;
    }
    image.front() ^= 1;
    assert(check() == Error::digest);
    image.front() ^= 1;
    image.back() ^= 1;
    assert(check() == Error::digest);
    image.back() ^= 1;
    image.push_back(0);
    assert(check() == Error::format);
    image.pop_back();
    assert(verify(image.data(), image.size(), record.data(), record.size(), trust.data(),
                  trust.size(), Role::edu_driver) == Error::role);
    assert(verify(image.data(), image.size(), record.data(), record.size(), trust.data(),
                  trust.size(), Role::none) == Error::role);
    for (size_t n = 0; n < record.size(); ++n) {
        assert(verify(image.data(), image.size(), record.data(), n, trust.data(), trust.size(),
                      expected) == Error::bounds);
    }
    for (size_t n = 0; n < trust.size(); ++n) {
        assert(verify(image.data(), image.size(), record.data(), record.size(), trust.data(), n,
                      expected) == Error::bounds);
    }
    assert(verify(nullptr, 1, record.data(), record.size(), trust.data(), trust.size(), expected) ==
           Error::bounds);
    assert(verify(image.data(), 0, record.data(), record.size(), trust.data(), trust.size(),
                  expected) == Error::bounds);
    assert(verify(image.data(), image.size(), nullptr, record.size(), trust.data(), trust.size(),
                  expected) == Error::bounds);
    assert(verify(image.data(), image.size(), record.data(), record.size(), nullptr, trust.size(),
                  expected) == Error::bounds);
    assert(verify(image.data(), image.size(), record.data(), record.size(), trust.data(), 65,
                  expected) == Error::bounds);
    assert(verify(image.data(), image.size(), record.data(), record.size(), trust.data(),
                  trust.size(), Role(99)) == Error::role);
    record.push_back(0);
    assert(check() == Error::bounds);
    puts(
        "PASS: RFC Ed25519, SHA-512, signed role/build/ABI binding and malformed/tampered records");
}
