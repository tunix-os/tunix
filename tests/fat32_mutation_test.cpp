#include <kernel/fat32_mutation.hpp>
#include <tunix/abi.h>
#include <cassert>
#include <cstring>
#include <fstream>
#include <vector>
#include <memory>
#include <cstdio>
using namespace kernel;

struct Disk {
    std::vector<uint8_t> bytes;
    int remaining = -1;
    bool poisoned = false;
    unsigned syncs = 0;
    bool defer = false;
    long fence_error = 0;
    size_t largest_read = 0;
    uint64_t watched_start = 0, watched_end = 0;
    bool data_fenced = false, metadata_seen = false;

    partition::Writer writer() {
        const uint32_t sector = bytes[11] | uint32_t(bytes[12]) << 8;
        return {{this, bytes.size() / sector, sector,
                 [](void* p, uint64_t off, void* out, size_t n) {
                     auto& d = *static_cast<Disk*>(p);
                     if (off > d.bytes.size() || n > d.bytes.size() - off)
                         return false;
                     if (n > d.largest_read)
                         d.largest_read = n;
                     std::memcpy(out, d.bytes.data() + off, n);
                     return true;
                 }},
                this,
                [](void* p, uint64_t off, const void* in, size_t n) -> long {
                    auto& d = *static_cast<Disk*>(p);
                    if (d.remaining == 0)
                        return -TU_EIO;
                    if (d.remaining > 0)
                        --d.remaining;
                    if (off > d.bytes.size() || n > d.bytes.size() - off)
                        return -TU_EIO;
                    if (d.watched_end && off < d.watched_end && off + n > d.watched_start) {
                        assert(d.data_fenced); // Fresh cluster bytes precede FAT reachability.
                        d.metadata_seen = true;
                    }
                    std::memcpy(d.bytes.data() + off, in, n);
                    return 0;
                },
                [](void* p) -> long {
                    auto& d = *static_cast<Disk*>(p);
                    if (!d.fence_error)
                        d.data_fenced = true;
                    ++d.syncs;
                    return static_cast<Disk*>(p)->fence_error;
                },
                [](void* p, long) { static_cast<Disk*>(p)->poisoned = true; },
                nullptr,
                nullptr,
                defer};
    }
};

int main(int argc, char** argv) {
    assert(argc == 3);
    std::ifstream input(argv[1], std::ios::binary);
    Disk disk{{std::istreambuf_iterator<char>(input), {}}};
    auto work = std::make_unique<fat32::MutationWorkspace>();
    fat32::Mutator writer;
    assert(!writer.open(disk.writer(), *work));
    auto root = writer.volume().root();
    fat32::Entry dir, nested, file, victim, replaced, found;
    constexpr uint64_t now = 1793200000;
    assert(!writer.create(root, "new directory", true, now, dir));
    assert(!writer.create(dir, "nested", true, now, nested));
    assert(!writer.create(dir, "café ☃ file.txt", false, now, file));
    const char data[] = "persistent FAT32 bytes\n";
    assert(writer.write(file, 8193, data, sizeof(data) - 1, now) == sizeof(data) - 1);
    std::vector<unsigned char> bytes(file.size);
    assert(!writer.volume().read(file, 0, bytes.data(), bytes.size()));
    for (unsigned i = 0; i < 8193; ++i)
        assert(!bytes[i]);
    assert(!std::memcmp(bytes.data() + 8193, data, sizeof(data) - 1));
    assert(!writer.truncate(file, 13, now));
    assert(!writer.truncate(file, 8192, now));
    bytes.resize(8192);
    assert(!writer.volume().read(file, 0, bytes.data(), bytes.size()));
    for (auto c : bytes)
        assert(!c);
    assert(!writer.truncate(file, 0, now));
    assert(writer.write(file, 0, data, sizeof(data) - 1, now) == sizeof(data) - 1);
    assert(!writer.create(nested, "victim", false, now, victim));
    assert(writer.write(victim, 0, data, sizeof(data) - 1, now) == sizeof(data) - 1);
    assert(!writer.rename(dir, file, nested, "victim", replaced, now));
    assert(replaced.identity == victim.identity && !replaced.linked);
    assert(!writer.drop(replaced));
    assert(writer.unlink(dir, nested, true, now) == -TU_ENOTEMPTY);
    assert(writer.rename(root, dir, nested, "cycle", replaced, now) == -TU_EINVAL);
    assert(!writer.rename(dir, nested, root, "moved", replaced, now));
    assert(!writer.rename(nested, file, nested, "ViCtIm", replaced, now));
    assert(!writer.volume().lookup(nested, "victim", found));
    assert(!std::strcmp(found.name, "ViCtIm"));
    assert(!writer.unlink(nested, file, false, now));
    // Unlink does not release storage until the last open inode is retired.
    assert(!writer.volume().read(file, 0, bytes.data(), sizeof(data) - 1));
    assert(!std::memcmp(bytes.data(), data, sizeof(data) - 1));
    assert(!writer.drop(file));
    assert(!writer.unlink(root, nested, true, now) && !writer.drop(nested));
    assert(!writer.unlink(root, dir, true, now) && !writer.drop(dir));
    assert(!writer.create(root, "persist.txt", false, now, file));
    assert(writer.write(file, 0, data, sizeof(data) - 1, now) == sizeof(data) - 1);
    const auto saved = disk.bytes;
    assert(writer.create(root, "PERSIST.TXT", false, now, found) == -TU_EEXIST);
    assert(writer.create(root, "bad:name", false, now, found) == -TU_EINVAL);
    assert(disk.bytes == saved);
    assert(!writer.close());
    std::ofstream output(argv[2], std::ios::binary);
    output.write(reinterpret_cast<const char*>(disk.bytes.data()), disk.bytes.size());
    output.close();
    fat32::Volume reopened;
    assert(!reopened.open(disk.writer().reader));
    assert(!reopened.lookup(reopened.root(), "persist.txt", found));
    assert(!reopened.read(found, 0, bytes.data(), sizeof(data) - 1));
    assert(!std::memcmp(bytes.data(), data, sizeof(data) - 1));
    {
        Disk buffered{disk.bytes};
        buffered.defer = true;
        auto scratch = std::make_unique<fat32::MutationWorkspace>();
        fat32::Mutator m;
        assert(!m.open(buffered.writer(), *scratch));
        auto parent = m.volume().root();
        fat32::Entry batched;
        assert(!m.create(parent, "batch-test", false, now, batched));
        std::vector<uint8_t> data(65536), result(65536);
        for (size_t i = 0; i < data.size(); ++i)
            data[i] = uint8_t(i ^ (i >> 8));
        const auto sector = buffered.bytes[11] | uint32_t(buffered.bytes[12]) << 8;
        const auto reserved = buffered.bytes[14] | uint32_t(buffered.bytes[15]) << 8;
        const auto fat_sectors = buffered.bytes[36] | uint32_t(buffered.bytes[37]) << 8 |
                                 uint32_t(buffered.bytes[38]) << 16 |
                                 uint32_t(buffered.bytes[39]) << 24;
        buffered.watched_start = uint64_t(reserved) * sector;
        buffered.watched_end = buffered.watched_start +
                               uint64_t(buffered.bytes[16]) * fat_sectors * sector;
        buffered.data_fenced = false;
        for (unsigned i = 0; i < 4; ++i)
            assert(m.write(batched, uint64_t(i) * data.size(), data.data(), data.size(), now) ==
                   long(data.size()));
        assert(buffered.metadata_seen);
        buffered.watched_end = 0;
        // Cross multiple coalesced runs from an unaligned offset.
        std::vector<uint8_t> unaligned(170003);
        assert(!m.volume().read(batched, 17, unaligned.data(), unaligned.size()));
        for (size_t i = 0; i < unaligned.size(); ++i)
            assert(unaligned[i] == data[(i + 17) % data.size()]);
        const auto before_sync = buffered.syncs;
        data[0] ^= 0xff;
        assert(m.write(batched, 0, data.data(), data.size(), now) == long(data.size()));
        assert(buffered.syncs == before_sync && !m.sync() && buffered.syncs == before_sync + 1);
        assert(m.write(batched, 0, data.data(), data.size(), now, true) == long(data.size()));
        assert(buffered.syncs == before_sync + 2);
        assert(m.write(batched, 0, data.data(), 1, now) == 1);
        buffered.fence_error = -TU_EIO;
        assert(m.sync() == -TU_EIO && buffered.poisoned && m.close() == -TU_EIO);
    }
    // A late publishing error is sticky and never writes a clean shutdown flag.
    fat32::Mutator failed;
    assert(!failed.open(disk.writer(), *work));
    auto failed_root = failed.volume().root();
    disk.remaining = 1;
    assert(failed.create(failed_root, "failure", true, now, found) == -TU_EIO);
    assert(disk.poisoned && failed.close() == -TU_EIO);
    assert(failed.write(found, 0, data, 1, now) == -TU_EIO);
    std::puts("FAT32 mutation, namespace, persistence and failure tests passed");
}
