#pragma once
#include <kernel/vfs_path.hpp>
#include <stddef.h>
#include <kernel/credentials.hpp>

namespace kernel::vfs {
struct ImageStorage;

struct ImageMetadata {
    uint64_t bytes = 0;
    uint32_t mode = 0, uid = 0, gid = 0;
    bool nosuid = true;
};

/**
 * Immutable ELF bytes. Embedded spans are trusted boot-long storage; copied
 * spans retain their source path/media lease through final VM/descriptor release.
 */
class Image {
public:
    constexpr Image() = default;

    Image(const uint8_t* begin, const uint8_t* end, ImageMetadata metadata = {})
        : data_(begin), bytes_(size_t(end - begin)), metadata_(metadata) {}

    Image(const Image&);
    Image(Image&&);
    Image& operator=(const Image&);
    Image& operator=(Image&&);
    ~Image();
    void reset();
    void swap(Image&);

    const uint8_t* data() const {
        return data_;
    }

    size_t size() const {
        return bytes_;
    }

    const ImageMetadata& metadata() const {
        return metadata_;
    }

private:
    friend long snapshot(const Path&, uint32_t, Image&, const security::Credentials*, unsigned);
    const uint8_t* data_ = nullptr;
    size_t bytes_ = 0;
    ImageStorage* storage_ = nullptr;
    ImageMetadata metadata_{};
};

constexpr size_t image_limit = 16 * 1024 * 1024;
/**
 * Caller has authorized the requested operation against immutable metadata.
 * Only explicitly opted-in, stable image sources can produce a snapshot.
 */
long snapshot(const Path&, uint32_t charging_uid, Image&, const security::Credentials* = nullptr,
              unsigned access = 0);
bool initialize_images();

struct ImageStatistics {
    size_t objects, bytes, pending;
};

ImageStatistics image_statistics();
/**
 * Diagnostic maintenance callers only; never wait while holding VM/VFS locks.
 */
void drain_images();
}
