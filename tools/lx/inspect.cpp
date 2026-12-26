// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

// Host preflight. Use the same byte reader and geometry checks as the
// kernel without ever mapping candidate code into the checker.
#include <tunix/abi.h>
#include <tunix/elf_properties.hpp>
#include <tunix/image_layout.hpp>
#include <tunix/linux_dependencies.hpp>
#include <cstdio>
#include <cstring>
#include <elf.h>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

namespace {
using namespace tunix::loader;

int fail(const char* message) {
    std::fprintf(stderr, "%s\n", message);
    return 1;
}
} // namespace

int main() {
    struct stat info{};
    if (fstat(STDIN_FILENO, &info) || !S_ISREG(info.st_mode) || info.st_size < 0)
        return fail("expected a regular input file");
    const auto bytes = static_cast<size_t>(info.st_size);
    auto read = [&](uint64_t offset, void* dest, size_t size) {
        return offset <= bytes && size <= bytes - offset &&
               pread(STDIN_FILENO, dest, size, offset) == static_cast<ssize_t>(size);
    };
    Elf header{};
    if (!read(0, &header, sizeof(header)) || (header.type != ET_DYN && header.type != ET_EXEC))
        return fail("expected ET_EXEC or ET_DYN");
    // Fixed-address programs must pass the same segment bounds, alignment
    // and W^X checks. Normalise only the geometry checker's DSO discriminator.
    const auto type = header.type;
    header.type = ET_DYN;
    if (!image_header(header, bytes))
        return fail("invalid x86-64 ELF header");
    std::vector<Phdr> ph(header.phnum);
    ImageLayout layout;
    if (!read(header.phoff, ph.data(), ph.size() * sizeof(Phdr)) ||
        !image_layout(header, ph.data(), bytes, layout))
        return fail("invalid load geometry or W+X segment");

    header.type = type;
    if (header.ident[EI_OSABI] != ELFOSABI_NONE && header.ident[EI_OSABI] != ELFOSABI_GNU)
        return fail("expected System V or GNU/Linux OSABI");
    tunix::elf::X86Features features;
    if (!tunix::elf::x86_features(read, bytes, header.phoff, header.phnum, header.phentsize,
                                  features))
        return fail("invalid GNU property");
    bool dynamic = false, entry = false, stack = false;
    std::string interpreter;
    for (const auto& p : ph) {
        switch (p.type) {
        case PT_LOAD:
            if (type == ET_EXEC && p.memory_bytes &&
                (p.address < 0x10000 || p.address + p.memory_bytes > ImageLayout::maximum - 4096))
                return fail("fixed segment outside user address space");
            if ((p.flags & PF_X) && header.entry >= p.address &&
                header.entry - p.address < p.file_bytes)
                entry = true;
            break;
        case PT_INTERP:
            if (!interpreter.empty() || p.file_bytes < 2 || p.file_bytes > TU_PATH_MAX)
                return fail("invalid interpreter size or count");
            interpreter.resize(p.file_bytes);
            if (!read(p.offset, interpreter.data(), interpreter.size()) || interpreter[0] != '/' ||
                interpreter.back() != '\0')
                return fail("invalid interpreter");
            interpreter.pop_back();
            for (unsigned char c : interpreter)
                if (c < ' ' || c >= 127)
                    return fail("unsupported interpreter name");
            break;
        case PT_DYNAMIC:
            if (dynamic || !valid_dynamic_table(ph.data(), ph.size(), p))
                return fail("invalid dynamic table");
            dynamic = true;
            break;
        case PT_GNU_STACK:
            if (stack || p.flags & PF_X)
                return fail("duplicate or executable stack");
            stack = true;
            break;
        }
    }
    if ((type == ET_EXEC || !interpreter.empty() || header.entry) && !entry)
        return fail("entry point outside executable file data");
    // Each role is a structural candidate only. CET and the exact provider
    // set are independent checks, and neither constitutes permission.
    std::string roles;
    if (linux_object(header, ph.data(), LinuxUse::program, read))
        roles += "program ";
    if (linux_object(header, ph.data(), LinuxUse::interpreter, read))
        roles += "interpreter ";
    if (linux_object(header, ph.data(), LinuxUse::library, read))
        roles += "library ";
    const auto mask = features.present ? std::to_string(features.bits) : "-";
    std::printf("%s\t%s\t%s\t%s\t%s\t%s\t%u\n", type == ET_EXEC ? "EXEC" : "DYN",
                features.shadow_stack() ? "declared" : "unmarked", mask.c_str(),
                dynamic ? "dynamic" : "static", interpreter.c_str(), roles.c_str(),
                features.isa_needed);
    if (!linux_dependencies(header, ph.data(), read, [](auto action, auto name, auto version) {
            return std::printf("%s\t%s\t%s\n", action, name, version) >= 0;
        }))
        return fail("invalid Linux dependency or symbol version record");
}
