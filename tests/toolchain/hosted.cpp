// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "identity.hpp"
#include <atomic>
#include <cstring>
#include <dlfcn.h>
#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <thread>
#include <vector>

static std::atomic<unsigned> retired;

struct Owner {
    ~Owner() {
        ++retired;
    }
};

thread_local Owner owner;
static std::vector<int> values{1, 2, 3};

int main() {
    std::thread worker([] {
        (void)&owner;
        values.push_back(4);
    });
    worker.join();
    if (retired != 1 || values.size() != 4 || !std::filesystem::is_directory("/tmp"))
        return 1;
    void* module = dlopen("/usr/lib/libgnu-probe.so", RTLD_NOW);
    if (!module) {
        std::cerr << dlerror() << '\n';
        return 2;
    }
    auto raise = reinterpret_cast<void (*)()>(dlsym(module, "raise_error"));
    auto identity = reinterpret_cast<gnu_probe::Identity (*)()>(dlsym(module, "probe_identity"));
    if (!raise || !identity)
        return 3;
    auto [counter, type] = identity();
    if (counter != &gnu_probe::shared_counter || type != &typeid(gnu_probe::Tag))
        return 5;
    bool caught = false;
    try {
        raise();
    } catch (const std::runtime_error& error) {
        caught = !std::strcmp(error.what(), "tunix exception");
    }
    if (!caught || dlclose(module))
        return 4;
    std::cout << "GNU hosted C++ passed" << std::endl;
}
