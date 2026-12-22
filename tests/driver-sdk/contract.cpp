// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/driver_contract.hpp>
#include <cassert>
#include <cstring>
#include <fstream>
#include <iterator>
#include <vector>

static std::vector<uint8_t> read(const char* path) {
    std::ifstream stream(path, std::ios::binary);
    assert(stream);
    return {std::istreambuf_iterator<char>(stream), {}};
}

int main(int argc, char** argv) {
    assert(argc == 3);
    auto elf = read(argv[1]);
    auto contract = read(argv[2]);
    assert(contract.back() == '\n');
    contract.pop_back();
    const auto accepted = [&] {
        return kernel::service_image::matches_contract(
            elf.data(), elf.size(), reinterpret_cast<const char*>(contract.data()),
            contract.size());
    };
    assert(accepted());
    contract.front() ^= 1;
    assert(!accepted());
    contract.front() ^= 1;
    // Force the program header table beyond the immutable image.
    std::memset(elf.data() + 32, 0xff, 8);
    assert(!accepted());
}
