// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/vfs_path.hpp>
#include <stddef.h>
#include <kernel/credentials.hpp>

namespace kernel::cache {
class FramePin;
struct Object;
}

namespace kernel::vfs {
struct ImageStorage;

struct ImageMetadata {
    uint64_t bytes = 0;
    uint32_t mode = 0, uid = 0, gid = 0;
    bool nosuid = true;
};

/**
 * Immutable ELF source. Embedded spans are boot-long storage; disk executables
 * retain an inode image lease and read pages lazily. O_IMAGE snapshots stay copied.
 * Permanent embedded sources and canonical inode pages can supply shared frames.
 * data() may be null for a nonempty lazy source; use read() outside VM locks.
 */
class Image {
public:
    constexpr Image() = default;

    /** Borrow immutable bytes through all copies/mappings. permanent additionally
     * promises boot-long lifetime and permits a retained clean-cache identity. */
    Image(const uint8_t* begin, const uint8_t* end, ImageMetadata metadata = {},
          bool permanent = false)
        : data_(begin), bytes_(size_t(end - begin)), metadata_(metadata), permanent_(permanent) {}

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

    /** Fallible source read; never call with VM topology or backend locks held. */
    long read(uint64_t offset, void* output, size_t bytes) const;

    /** SHA-256 over this exact immutable image. Concurrent checks of a shared
     * source lease reuse its digest. Call in sleepable context outside VM locks.
     * On failure the caller's digest remains unchanged. */
    long sha256(uint8_t (&digest)[32]) const;

    /** Pin a clean canonical page outside VM locks; ENOTSUP means copy the
     * source instead. output must be empty; offset selects a complete 4-KiB page. The Image
     * must outlive the pin; no writable alias may ever reach this frame. */
    long pin_page(uint64_t offset, cache::FramePin&) const;
    /// Borrow the canonical cache incarnation while retaining this Image.
    /// Null selects copied/private backing; call outside VM topology locks.
    cache::Object* page_cache() const;

    size_t size() const {
        return bytes_;
    }

    const ImageMetadata& metadata() const {
        return metadata_;
    }

private:
    friend long snapshot(const Path&, uint32_t, Image&, const security::Credentials*, unsigned,
                         bool, bool);
    const uint8_t* data_ = nullptr;
    size_t bytes_ = 0;
    ImageStorage* storage_ = nullptr;
    ImageMetadata metadata_{};
    bool permanent_ = false; ///< True only for explicitly boot-long embedded bytes.
};

/**
 * Caller has authorized the requested operation against immutable metadata.
 * Only explicitly opted-in, stable image sources can produce a snapshot.
 * leased requests lazy source ownership for read-only DSO admission. Execute
 * access also selects lazy ownership when the backend supplies an image lease;
 * other sources retain copied-snapshot behavior under the RAM-backed resource
 * budget. Errors preserve output.
 */
long snapshot(const Path&, uint32_t charging_uid, Image&, const security::Credentials* = nullptr,
              unsigned access = 0, bool leased = false, bool force_copy = false);
bool initialize_images();

struct ImageStatistics {
    size_t objects; ///< Live and retiring image sources, including leases.
    size_t bytes;   ///< Bytes charged for full copies.
    size_t pending; ///< Sources awaiting sleepable teardown.
};

ImageStatistics image_statistics();
/**
 * Diagnostic maintenance callers only; never wait while holding VM/VFS locks.
 */
void drain_images();
}
