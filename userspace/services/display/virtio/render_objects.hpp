// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include "../../../../data/driver-sdk/include/tunix/driver/render_budget.hpp"
#include "../../../../data/driver-sdk/include/tunix/driver/render_slots.hpp"
#include "render_commands.hpp"
#include "virgl_batch.hpp"
#include "virgl_state.hpp"
#include "virgl_storage.hpp"
#include <tunix/internal/object_index.hpp>
#include <tunix/virgl.h>
#include <tunix/render_image.h>
#include <sys/ioctl.h>
#include <errno.h>
#include <time.h>
#include <unistd.h>
#include <new>
#include <stdlib.h>

namespace tunix::display::virtio {
// Driver-owned indices. The render event loop serializes all edits. References
// in queued SCM_RIGHTS messages count as live even after a context disappears.
template <class Driver> class RenderObjects {
    using Index = internal::ObjectIndex;
    using Node = internal::ObjectNode;

    struct Private;
    struct Texture {
        Node node;
        uint32_t handle, format;
        int watch;
        tunix_render_point written;
        bool immutable;
        SnapshotReceipt result;

        // Only snapshots which have never had a consumer attachment may
        // remain on a producer context. A sampler view can outlive its name.
        Private* producer;
        Texture* next;
        Texture** link;
        Texture* returned;
        uint64_t idle_since;
        uint64_t streaming_slot; ///< Slot ID only. A materialized leaf can outlive the slot.

        void insert(Texture*& list) {
            next = list;
            link = &list;
            if (next)
                next->link = &next;
            list = this;
        }

        void unlink() {
            *link = next;
            if (next)
                next->link = link;
            link = nullptr;
            next = nullptr;
        }
    };

    // Only the provider sees the backing leaf until a consumer actually
    // reads the image. A skipped frame can therefore reuse the same charge,
    // storage and watch without churning kernel objects.
    struct Slot {
        Node node;
        tunix::render::Presentation registration;
        Texture* backing{};
        uint64_t leaf_sequence{};
        int leaf = -1;
    };

    struct Binding {
        // A device attachment is unique per (context, allocation). Each
        // import owns a separately retiring name, even if Mesa is still
        // sampling an earlier view of the same immutable snapshot.
        Node first_name, by_allocation;
        uint32_t references, context;
        Texture* texture;
        int leaf;
        tunix_render_layout layout;
    };

    struct Private {
        Node node;
        uint32_t handle, context;
        uint64_t bytes;
        tunix_virgl_image layout;
        VirglStorage* storage;
        Texture* exports;

        // A source may supply both unconverted snapshots and a BGRA
        // conversion. Keep each returned FIFO in its own storage layout.
        // Neither kind can strand the other behind an incompatible head.
        struct Pool {
            Texture *first, *last;
        } native, converted;

        Pool& pool(uint32_t format) {
            return layout.format == format ? native : converted;
        }
    };

    Index private_;
    SurfaceArena windows_;
    bool have_windows_{};
    Index textures_, names_, attached_, slots_;
    Texture* idle_{};
    Texture** idle_tail_ = &idle_;
    Driver& driver_;
    tunix::render::RenderBudget budget_;

    static unsigned __int128 key(uint32_t context, uint64_t value) {
        return (static_cast<unsigned __int128>(context) << 64) | value;
    }

    // Returned slots form a FIFO per source layout and one global FIFO for eviction.
    // The oldest returned write is the most likely to have retired already.
    // Removing the global head also removes the head on that producer.
    void take(Texture& texture) {
        auto& pool = texture.producer->pool(texture.format);
        if (pool.first != &texture)
            _exit(1);
        if (!(pool.first = texture.returned))
            pool.last = nullptr;
        texture.returned = nullptr;
        if (!texture.next)
            idle_tail_ = texture.link;
        texture.unlink();
    }

    void recycle(Texture& texture) {
        texture.unlink();
        texture.streaming_slot = 0;
        auto& pool = texture.producer->pool(texture.format);
        if (pool.last)
            pool.last->returned = &texture;
        else
            pool.first = &texture;
        pool.last = &texture;
        texture.insert(*idle_tail_);
        idle_tail_ = &texture.next;

        // Match Mesa's one-second resource cache. An idle session has no
        // timer. Trim one cold slot per return, or drain under pressure.
        timespec now{};
        if (clock_gettime(CLOCK_MONOTONIC, &now) == 0) {
            constexpr uint64_t second = 1000000000;
            texture.idle_since = uint64_t(now.tv_sec) * second + now.tv_nsec;
            if (texture.idle_since - idle_->idle_since >= second)
                destroy(*idle_);
        }
    }

    // Called under the registry lock. The membership change drains submitted
    // writes, including one still referencing result during producer teardown.
    void disown(Texture& texture, uint32_t consumer = 0) {
        if (consumer)
            driver_.render_rebind(texture.handle, texture.producer ? texture.producer->context : 0,
                                  consumer);
        if (auto* source = texture.producer) {
            if (!consumer)
                driver_.render_resource(gpu_cmd::detach_resource, source->context, texture.handle);
            if (source->pool(texture.format).first == &texture)
                take(texture);
            else
                texture.unlink();
            texture.producer = nullptr;
        }
    }

    void destroy(Texture& texture) {
        disown(texture);
        driver_.render_drop_texture(texture.handle);
        close(texture.watch);
        free(&texture);
    }

    // Authenticate the leaf against this operating grant, even for images the
    // driver just created. Keep the actual storage format in the private
    // texture. Never interpret a legacy, untyped client request as XRGB.
    static int import_image(int fd, tunix_render_allocation& info,
                            tunix_render_single* layout = nullptr) {
        struct {
            tunix_render_image_source source;
            tunix_render_single view;
        } query{};

        query.source.fd = fd;
        query.view.image.version = TU_RENDER_IMAGE_VERSION;
        query.view.image.size = sizeof(query.view);
        if (ioctl(0, TU_RENDER_IMPORT_IMAGE, &query))
            return errno;
        const auto& image = query.view.image;
        if (image.modifier != TU_RENDER_MOD_PRIVATE || image.flags == TU_RENDER_PRESENTATION_SLOT ||
            !tunix_render_color_layout(image.format) || image.planes != 1 ||
            query.view.plane.offset || query.view.plane.stride != uint64_t(image.width) * 4)
            return EINVAL;
        if (layout)
            *layout = query.view;
        info = {image.provider,
                image.grant,
                image.allocation,
                {image.width, image.height, image.rights, 0}};
        return 0;
    }

    enum class Demand { required, ahead };

    // An optional allocation may fail. It must never evict another
    // producer's idle textures or trigger a descriptor-pressure sweep.
    template <class Allocate> int image_fd(Demand demand, Allocate allocate) {
        return demand == Demand::required ? allocate_fd(allocate) : allocate();
    }

    int create_texture(int fd, const tunix_render_allocation& allocation, Texture*& result,
                       Private* source = nullptr, uint32_t format = VIRGL_FORMAT_B8G8R8A8_UNORM,
                       Demand demand = Demand::required) {
        const int watch = image_fd(demand, [&] { return ioctl(fd, TU_RENDER_WATCH, nullptr); });
        if (watch < 0)
            return errno;
        auto* texture = static_cast<Texture*>(calloc(1, sizeof(Texture)));
        const int error =
            texture ? driver_.render_texture(allocation.layout, texture->handle, format) : ENOMEM;
        if (error) {
            close(watch);
            free(texture);
            return error;
        }
        if (source) {
            driver_.render_resource(gpu_cmd::attach_resource, source->context, texture->handle);
            texture->producer = source;
        }
        texture->watch = watch;
        texture->format = format;
        if (source)
            texture->insert(source->exports);
        if (!textures_.insert(texture->node, allocation.allocation, texture))
            _exit(1);
        result = texture;
        return 0;
    }

    int reuse(Texture& t, uint64_t sequence, uint32_t* wait_distance) {
        const uint64_t distance = sequence - t.written.sequence;
        const bool yield = wait_distance && distance && distance <= UINT32_MAX;
        switch (driver_.acquire_snapshot(t.result, !yield)) {
        case SnapshotResult::pending:
            // No mutation or command publication yet. The client can
            // wait on its own timeline without blocking other producers.
            if (!yield)
                _exit(1);
            *wait_distance = uint32_t(distance);
            return EAGAIN;
        case SnapshotResult::failed:
            return EIO;
        case SnapshotResult::ready:
            return 0;
        }
        _exit(1);
    }

    // The watch is disarmed after HUP. Complete the last device
    // write before rearming it. The kernel verifies that the exact old leaf
    // generation is gone, including references in SCM_RIGHTS messages.
    int snapshot(Private* source, const tunix_render_single& image, uint32_t format,
                 Texture*& target, int& leaf, uint32_t* wait_distance) {
        // A single source may also supply older consumers that only accept
        // BGRA. Reissue changes the identity, never the underlying layout.
        if (auto* spare = source ? source->pool(format).first : nullptr) {
            auto& t = *spare;
            if (t.format != format)
                _exit(1);
            if (int error = reuse(t, image.image.ready.sequence, wait_distance)) {
                if (error == EIO)
                    destroy(t);
                return error;
            }
            tunix_render_reissue next{t.watch, 0, uint64_t(t.node.key), image.image.ready.sequence};
            leaf = ioctl(0, TU_RENDER_REISSUE_IMAGE, &next);
            if (leaf >= 0) {
                take(t);
                t.insert(source->exports);
                if (!textures_.insert(t.node, next.allocation, &t))
                    _exit(1);
                target = &t;
                return 0;
            }
            // The last-close notification may still be retiring its own
            // reference. Leave this slot charged and use a separate one.
            if (errno != EBUSY && !reclaim(errno))
                return errno;
        }
        return new_snapshot(source, image, format, target, leaf, Demand::required);
    }

    int new_snapshot(Private* source, const tunix_render_single& image, uint32_t format,
                     Texture*& target, int& leaf, Demand demand) {
        leaf = image_fd(demand, [&] { return ioctl(0, TU_RENDER_CREATE_IMAGE, &image); });
        if (leaf < 0)
            return errno;
        tunix_render_allocation allocation{};
        int error = import_image(leaf, allocation);
        if (!error)
            error = create_texture(leaf, allocation, target, source, format, demand);
        if (error)
            close(leaf);
        return error;
    }

    // A slot that replaced skipped frames is still in demand. The first
    // consumer attachment has just retired earlier GPU work. Prepare the
    // next private texture at that boundary instead of draining unrelated
    // draws again on the next present. Never recycle the sampled texture.
    void replenish(Private& producer, const Texture& sampled, tunix_render_single& image) {
        if (producer.pool(sampled.format).first || image.image.flags != TU_RENDER_QUEUED_SNAPSHOT)
            return;
        auto* member = slots_.find(sampled.streaming_slot);
        if (!member)
            return;
        auto& slot = *static_cast<Slot*>(member->object);
        if (slot.backing || slot.leaf_sequence != sampled.written.sequence)
            return;

        // Charge a distinct allocation with this exact layout. No peer
        // receives this temporary leaf. Last close returns it to the normal
        // evictable pool. Reissue requires a fresh ID and a later point.
        image.image.allocation = image.image.grant = image.image.provider = 0;
        Texture* spare{};
        int leaf;
        if (new_snapshot(&producer, image, sampled.format, spare, leaf, Demand::ahead))
            return;
        close(leaf);
        retire(uint64_t(spare->node.key));
    }

    bool acquire(Texture& texture) {
        return !texture.immutable ||
               driver_.acquire_snapshot(texture.result, true) == SnapshotResult::ready;
    }

    // A private backing has a charged watch but no dispatcher subscription.
    // Slot destruction and failed publication take this path. Detach fences
    // any still outstanding write before the receipt can disappear.
    void discard(Slot& slot) {
        if (slot.leaf >= 0)
            close(slot.leaf);
        if (slot.backing) {
            if (!textures_.remove(slot.backing->node))
                _exit(1);
            destroy(*slot.backing);
        }
        slot.leaf = -1;
        slot.backing = nullptr;
    }

    void destroy(Slot& slot) {
        discard(slot);
        slot.~Slot();
        free(&slot);
    }

    int new_slot(const tunix_render_single& image, Slot*& slot, uint64_t& id, int& fd) {
        auto* storage = malloc(sizeof(Slot));
        if (!storage)
            return ENOMEM;
        slot = new (storage) Slot{};
        int error = slot->registration.create(0, image, id, fd);
        if (error && reclaim(error))
            error = slot->registration.create(0, image, id, fd);
        if (error)
            destroy(*slot);
        return error;
    }

    // No previous holder can name this private leaf. It may still describe
    // the slot's first frame. Give it the current immutable point on first
    // use, with a fresh identity and the same backing reservation.
    int materialize(Slot& slot, uint64_t sequence) {
        if (slot.leaf_sequence == sequence)
            return 0;
        auto& t = *slot.backing;
        if (!acquire(t))
            return EIO;
        if (slot.leaf >= 0) {
            close(slot.leaf);
            slot.leaf = -1;
        }
        tunix_render_reissue next{t.watch, 0, uint64_t(t.node.key), sequence};
        slot.leaf = allocate_fd([&] { return ioctl(0, TU_RENDER_REISSUE_IMAGE, &next); });
        if (slot.leaf < 0)
            return errno;
        if (!textures_.remove(t.node) || !textures_.insert(t.node, next.allocation, &t))
            _exit(1);
        slot.leaf_sequence = sequence;
        return 0;
    }

public:
    explicit RenderObjects(Driver& driver) : driver_(driver) {}

    /** Under the registry lock, evict only returned slots on memory or
     * descriptor exhaustion. True means a failed allocation can be retried.
     * Watches keep their full kernel charge until reissue or eviction. */
    bool reclaim(int error) {
        if (!idle_ || (error != ENOMEM && error != EMFILE && error != ENFILE))
            return false;
        while (idle_)
            destroy(*idle_);
        return true;
    }

    /** Under the registry lock. Only retry descriptor allocations which
     * leave ownership unchanged on failure. Includes scanout reservations. */
    template <class Allocate> int allocate_fd(Allocate allocate) {
        const int fd = allocate();
        return fd < 0 && reclaim(errno) ? allocate() : fd;
    }

    tunix::render::RenderBudget& budget() {
        return budget_;
    }

    void report_pressure() const {
        dprintf(2, "virtio-gpu: descriptor pressure private=%zu textures=%zu bindings=%zu\n",
                private_.count(), textures_.count(), names_.count());
    }

    int bind(uint32_t context, uint64_t sequence, uint32_t& issued, int fd, bool create,
             uint32_t& name, int& watch, uint64_t& identity, bool immutable = false) {
        tunix_render_single image{};
        tunix_render_import request{fd, 0, {}};
        if (immutable) {
            if (int error = import_image(fd, request.allocation, &image))
                return error;
        } else if (ioctl(0, TU_RENDER_IMPORT, &request))
            return errno;
        const auto& info = request.allocation;
        if (issued == UINT32_MAX)
            return EOVERFLOW;
        if (auto* attached = attached_.find(key(context, info.allocation))) {
            auto& entry = *static_cast<Binding*>(attached->object);
            if (!immutable || !entry.texture->immutable ||
                entry.layout.rights != TU_RENDER_SAMPLE || info.layout.rights != TU_RENDER_SAMPLE)
                return EEXIST;
            auto* alias = static_cast<Node*>(calloc(1, sizeof(Node)));
            if (!alias)
                return ENOMEM;
            name = ++issued;
            if (!names_.insert(*alias, key(context, name), &entry))
                _exit(1);
            ++entry.references; // Bounded by the monotonically issued name count.
            return 0;
        }
        auto* entry = static_cast<Binding*>(calloc(1, sizeof(Binding)));
        if (!entry)
            return ENOMEM;
        entry->leaf = allocate_fd([&] { return dup(fd); });
        if (entry->leaf < 0) {
            free(entry);
            return errno;
        }
        auto* node = textures_.find(info.allocation);
        auto* texture = node ? static_cast<Texture*>(node->object) : nullptr;
        int error = 0;
        if (create && !texture) {
            error = create_texture(fd, info, texture);
            if (!error) {
                watch = texture->watch;
                identity = info.allocation;
            }
        } else if (!texture)
            error = ESTALE;
        else if (immutable && (!texture->immutable || info.layout.rights != TU_RENDER_SAMPLE))
            error = EPERM;
        else if (!acquire(*texture))
            error = EIO;
        if (error) {
            close(entry->leaf);
            free(entry);
            return error;
        }
        // A sampler view can outlive the importing name. Once bound into
        // another context the producer must never recycle this backing.
        auto* producer = texture->producer;
        disown(*texture, context);
        if (immutable && producer && texture->streaming_slot)
            replenish(*producer, *texture, image);
        if (create) {
            if (!driver_.render_clear(context, texture->handle, info.layout))
                _exit(1);
            texture->written = {context, sequence};
        }
        entry->context = context;
        entry->references = 1;
        name = ++issued;
        entry->texture = texture;
        entry->layout = info.layout;
        if (!names_.insert(entry->first_name, key(context, name), entry) ||
            !attached_.insert(entry->by_allocation, key(context, info.allocation), entry))
            _exit(1);
        return 0;
    }

    int drop(uint32_t context, uint32_t name) {
        auto* node = names_.find(key(context, name));
        if (!node)
            return ENOENT;
        auto* entry = static_cast<Binding*>(node->object);
        if (!names_.remove(*node))
            _exit(1);
        if (node != &entry->first_name)
            free(node);
        if (--entry->references)
            return 0;
        driver_.render_resource(gpu_cmd::detach_resource, context, entry->texture->handle);
        if (!attached_.remove(entry->by_allocation))
            _exit(1);
        close(entry->leaf);
        free(entry);
        return 0;
    }

    // glClearTexSubImage cannot initialize compressed storage or a buffer.
    // Tile zero uploads through the same bounded staging space as client data.
    int initialize(const Private& r) {
        const auto& a = r.layout;
        const auto b = block(a.format);
        // Some hosts (GFX11) can return stale Z16 texels after a depth
        // clear followed by a transfer. Initializing only level zero by
        // transfer leaves the same hazard at higher LODs. Keep the whole
        // chain on one path. validate_image() excludes multisampled mips.
        const bool upload_depth = a.last_level && a.format == VIRGL_FORMAT_Z16_UNORM;
        for (unsigned level = 0; level <= a.last_level; ++level) {
            const auto size = mip(a, level);
            if (a.target != buffer && !b.compressed() && !upload_depth) {
                // CLEAR_TEXTURE uses GL coordinates. Unlike transfer boxes,
                // a 1D array selects layers along Y, with depth exactly one.
                const unsigned rows = a.target == line_array ? size.slices : size.height;
                const unsigned slices = a.target == line_array ? 1 : size.slices;
                if (!driver_.render_clear(r.context, r.handle,
                                          {size.width, rows, TU_RENDER_TARGET, 0}, 0, level,
                                          slices))
                    return EIO;
                continue;
            }
            const bool raw = a.target == buffer;
            const unsigned step = raw ? TU_RENDER_VIRGL_COMMAND_BYTES : size.width;
            const auto row = raw ? 0u : unsigned(b.row(size.width));
            const auto lines = raw ? 1u : b.height * (TU_RENDER_VIRGL_COMMAND_BYTES / row + 1);
            for (unsigned z = 0; z < size.slices; ++z) {
                for (unsigned y = 0; y < size.height; y += lines) {
                    for (unsigned x = 0; x < size.width; x += step) {
                        const auto w = step < size.width - x ? step : size.width - x;
                        const auto h = lines < size.height - y ? lines : size.height - y;
                        tunix_virgl_box box{{0, x, y, w, h}, row, 0, level, z};
                        const auto bytes = raw ? w : row * b.rows(h);
                        if (auto e = driver_.virgl_transfer(r.context, r.handle, box, nullptr,
                                                            bytes, true))
                            return e;
                    }
                }
            }
        }
        return 0;
    }

    int create_private(uint32_t context, uint32_t& issued, tunix_virgl_image layout, uint32_t& name,
                       int peer = -1, void* lane = nullptr) {
        const bool mapped = peer >= 0;
        if (mapped && (!lane || !driver_.host_bytes()))
            return ENOTSUP;
        uint64_t bytes;
        if (auto error = mapped ? VirglStorage::layout(layout, driver_.caps(), bytes)
                                : validate_image(layout, driver_.caps(), bytes))
            return error;
        const auto extra = sizeof(Private) + (mapped ? sizeof(VirglStorage) : 0);
        if (issued == UINT32_MAX || __builtin_add_overflow(bytes, extra, &bytes))
            return EOVERFLOW;
        auto* resource = static_cast<Private*>(calloc(1, extra));
        if (!resource)
            return ENOMEM;
        int error = budget_.acquire(bytes);
        if (error && reclaim(error))
            error = budget_.acquire(bytes);
        if (error) {
            free(resource);
            return error;
        }
        if (mapped) {
            if (!have_windows_)
                have_windows_ = windows_.initialize(0, driver_.host_bytes());
            static_assert(alignof(Private) >= alignof(VirglStorage));
            resource->storage = new (resource + 1) VirglStorage{};
            if (!windows_.reserve_bytes(layout.width, resource->storage->extent)) {
                budget_.release(bytes);
                free(resource);
                return ENOMEM;
            }
        }
        error = driver_.render_image(layout, resource->handle, mapped ? context : 0);
        if (!error) {
            driver_.render_resource(gpu_cmd::attach_resource, context, resource->handle);
            resource->layout = layout;
            resource->context = context;
            error = initialize(*resource);
            if (!error && mapped)
                error = resource->storage->publish(driver_, peer, resource->handle, lane);
            if (error) {
                driver_.render_resource(gpu_cmd::detach_resource, context, resource->handle);
                driver_.render_resource(gpu_cmd::unref, 0, resource->handle);
            }
        }
        if (error) {
            release_extent(*resource);
            budget_.release(bytes);
            free(resource);
            return error;
        }
        resource->bytes = bytes;
        name = ++issued;
        if (!private_.insert(resource->node, key(context, name), resource))
            _exit(1);
        return 0;
    }

    int claim_slot(uint32_t context, int input, int& output) {
        uint64_t id{};
        if (int error = tunix::render::Presentation::identify(0, input, id))
            return error;
        auto* node = slots_.find(id);
        if (!node)
            return ESTALE;
        auto& slot = *static_cast<Slot*>(node->object);
        return slot.registration.claim(context, output);
    }

    int acquire_slot(uint32_t context, uint64_t allocation, uint64_t sequence, int& watch,
                     uint64_t& identity, int& output) {
        auto* node = slots_.find(allocation);
        if (!node)
            return ESTALE;
        auto& slot = *static_cast<Slot*>(node->object);
        if (!slot.registration.readable(context, sequence) || !slot.backing)
            return ESTALE;
        const bool skipped = slot.leaf_sequence != sequence;
        if (int error = materialize(slot, sequence))
            return error;
        // Hand the private watch to the general dispatcher. The backing
        // now has ordinary immutable lifetime, independent of slot release,
        // client disconnect and resource deletion.
        watch = slot.backing->watch;
        identity = uint64_t(slot.backing->node.key);
        output = slot.leaf;
        slot.backing->streaming_slot = skipped ? allocation : 0;
        slot.backing = nullptr;
        slot.leaf = -1;
        return 0;
    }

    int export_private(uint32_t context, uint64_t sequence, uint32_t source_name, int& watch,
                       uint64_t& identity, int& reply, VirglState* stream, const char* lane,
                       tunix_virgl_submit batch, uint32_t& wait_distance,
                       const uint64_t* registration) {
        auto* node = private_.find(key(context, source_name));
        if (!node)
            return ENOENT;
        auto& source = *static_cast<Private*>(node->object);
        // Only full-color images can become a public presentation leaf.
        if (source.layout.target != plane || source.layout.samples > 1 ||
            !presentable(source.layout.format))
            return EINVAL;
        const auto width = source.layout.width, height = source.layout.height;
        SnapshotColor color = snapshot_colors[0]; // BGRA conversion for legacy and sRGB exports.
        if (batch.flags & TU_VIRGL_NATIVE_COLOR) {
            for (auto candidate : snapshot_colors)
                if (candidate.virgl == source.layout.format)
                    color = candidate;
            if (color.virgl != source.layout.format ||
                !(snapshot_layouts(driver_.caps()) & tunix_render_color_layout(color.image)))
                return ENOTSUP;
        }
        // VirGL owns the physical tiling. Describe the logical pixels only.
        // Each export gets a fresh identity. The provider checks the exact
        // completion before exposing any pixels from a queued snapshot.
        const uint64_t pitch = uint64_t(width) * 4;
        uint64_t bytes;
        if (__builtin_mul_overflow(pitch, height, &bytes))
            return EOVERFLOW;
        tunix_render_single image{{TU_RENDER_IMAGE_VERSION,
                                   sizeof(image),
                                   0,
                                   0,
                                   0,
                                   width,
                                   height,
                                   color.image,
                                   1,
                                   TU_RENDER_MOD_PRIVATE,
                                   bytes,
                                   TU_RENDER_SAMPLE,
                                   stream ? TU_RENDER_QUEUED_SNAPSHOT : TU_RENDER_SNAPSHOT,
                                   {context, sequence}},
                                  {0, pitch, bytes}};
        auto* wait = batch.flags & TU_VIRGL_YIELD_REUSE ? &wait_distance : nullptr;
        Slot* slot{};
        const bool first = registration && !*registration;
        if (first) {
            if (auto error = new_slot(image, slot, identity, reply))
                return error;
        } else if (registration) {
            auto* member = slots_.find(*registration);
            if (!member)
                return ESTALE;
            slot = static_cast<Slot*>(member->object);
            if (auto error = slot->registration.writable(image))
                return error;
            // A window may rotate between multiple source resources of
            // equal size. Only reuse a still-attached context-local backing.
            if (slot->backing && slot->backing->producer != &source)
                discard(*slot);
        }

        int leaf = -1;
        Texture* target = slot ? slot->backing : nullptr;
        // An acquired leaf is removed from its slot before the consumer
        // receives it. A remaining backing therefore has no external readers.
        // writable() verified the previous release and the producer above
        // is unchanged. Queue the next blit in that same VirGL context:
        // its receipt covers both writes, without waiting for the CPU to
        // observe the first fence. Reissued public leaves still use reuse().
        if (!target) {
            if (auto error =
                    snapshot(stream ? &source : nullptr, image, color.virgl, target, leaf, wait)) {
                if (first)
                    destroy(*slot);
                return error;
            }
            if (slot) {
                slot->backing = target;
                slot->leaf = leaf;
                slot->leaf_sequence = sequence;
            } else {
                watch = target->watch;
                identity = uint64_t(target->node.key);
            }
        }
        if (!stream)
            driver_.render_resource(gpu_cmd::attach_resource, context, target->handle);
        RenderBlit region{{1, 0, 0, width, height}, {2, 0, 0, width, height}};
        BlitSubmission draw{};
        Header header{};
        header.context = context;
        auto resolve = [&](uint32_t name, RenderAccess, RenderView& view) {
            view = name == 1 ? RenderView{source.handle, width, height, source.layout.format}
                             : RenderView{target->handle, width, height, target->format};
            return true;
        };
        if (!encode_blit(region, header, resolve, draw))
            _exit(1);
        if (stream) {
            const int error =
                virgl(context, *stream, sequence, lane, batch, &draw, &target->result);
            if (error) {
                if (first)
                    destroy(*slot);
                else if (slot)
                    discard(*slot);
                else {
                    // Only a regular export has already promised the
                    // dispatcher a backing watch on this path.
                    disown(*target);
                    close(leaf);
                }
                return error;
            }
        } else {
            if (!driver_.render_blit(context, draw))
                _exit(1);
            driver_.render_resource(gpu_cmd::detach_resource, context, target->handle);
        }
        target->immutable = true;
        target->written = {context, sequence};
        if (first) {
            if (!slots_.insert(slot->node, identity, slot))
                _exit(1);
            watch = slot->registration.watch();
        }
        if (slot)
            slot->registration.publish(sequence);
        else
            reply = leaf;
        return 0;
    }

    void release_extent(Private& resource) {
        if (!resource.storage)
            return;
        if (!windows_.release(resource.storage->extent))
            _exit(1);
        resource.storage->~VirglStorage();
    }

    int release_private(uint32_t context, uint32_t name, VirglState* state = nullptr) {
        auto* node = private_.find(key(context, name));
        if (!node)
            return drop(context, name);
        auto* resource = static_cast<Private*>(node->object);
        // Published leaves can outlive their source, but never carry a
        // pointer into the retired producer or its completion page.
        while (resource->exports)
            disown(*resource->exports);
        while (resource->native.first)
            destroy(*resource->native.first);
        while (resource->converted.first)
            destroy(*resource->converted.first);
        if (state)
            driver_.detach_transfer(state->transfer, resource->handle);
        if (resource->storage)
            resource->storage->withdraw(driver_, resource->handle);
        driver_.render_resource(gpu_cmd::detach_resource, context, resource->handle);
        driver_.render_resource(gpu_cmd::unref, 0, resource->handle);
        if (!private_.remove(*node))
            _exit(1);
        release_extent(*resource);
        budget_.release(resource->bytes);
        free(resource);
        return 0;
    }

    int import_private(uint32_t context, uint32_t& issued, int fd, uint32_t& name) {
        int unused_watch = -1;
        uint64_t unused_identity{};
        return bind(context, 0, issued, fd, false, name, unused_watch, unused_identity, true);
    }

    int transfer_private(uint32_t context, const tunix_virgl_request& req, void* lane, size_t span,
                         VirglState* state) {
        const bool queued = req.operation == TU_RENDER_VIRGL_QUEUE_UPLOAD;
        const bool direct = queued || req.operation == TU_RENDER_VIRGL_WRITE_DIRECT ||
                            req.operation == TU_RENDER_VIRGL_READ_DIRECT;
        const bool extended = direct || req.operation == TU_RENDER_VIRGL_WRITE_BOX ||
                              req.operation == TU_RENDER_VIRGL_READ_BOX;
        const auto& v2 = req.arguments.virgl_transfer;
        const auto box =
            extended ? req.arguments.box : tunix_virgl_box{v2.rect, v2.stride, v2.offset, 0, 0};
        const auto* node = private_.find(key(context, box.rect.name));
        if (!node)
            return ENOENT;
        const auto& r = *static_cast<const Private*>(node->object);
        uint32_t bytes;
        if (r.storage || !validate_box(r.layout, box, span, bytes))
            return EINVAL;
        const bool upload = queued || req.operation == TU_RENDER_VIRGL_UPLOAD ||
                            req.operation == TU_RENDER_VIRGL_WRITE_BOX ||
                            req.operation == TU_RENDER_VIRGL_WRITE_DIRECT;
        if (direct && (!state || !state->transfer.identity))
            return EINVAL;
        if (direct && !upload && box.offset < state->transfer.upload_bytes)
            return EINVAL;
        if (direct && upload && state->transfer.staging) {
            // The legacy direct op has already supplied its single box.
            return virgl(context, *state, req.sequence, reinterpret_cast<const char*>(&box),
                         {1, 0, 0, 0}, nullptr, nullptr, !queued);
        }
        if (!direct && state)
            driver_.detach_transfer(state->transfer, r.handle);
        // Query buffers use attached iovecs as authoritative storage. Only
        // ordinary GPU resources can keep a transient pixel window attached.
        return driver_.virgl_transfer(
            context, r.handle, box, direct ? nullptr : static_cast<char*>(lane) + box.offset, bytes,
            upload, direct ? state : nullptr, r.layout.bind != VIRGL_BIND_CUSTOM,
            queued || (direct && !upload) ? req.sequence : 0);
    }

    /** Encode typed uploads, translate a private command copy, then append
     * the provider's blit. Only the middle span is client command language.
     * Invalid tails publish no prefix and leave no speculative state behind. */
    int virgl(uint32_t context, VirglState& state, uint64_t sequence, const char* wire,
              tunix_virgl_submit batch, const BlitSubmission* blit = nullptr,
              SnapshotReceipt* result = nullptr, bool synchronous = false) {
        const uint32_t bytes = batch.uploads * sizeof(PixelCopy) + batch.commands +
                               (blit ? TU_VIRGL_SNAPSHOT_BYTES : 0);
        bool published = false;
        auto prepare = [&](uint8_t* out, auto publish) {
            auto* copies = reinterpret_cast<PixelCopy*>(out);
            for (unsigned i = 0; i < batch.uploads; ++i) {
                tunix_virgl_box box;
                memcpy(&box, wire + i * sizeof(box), sizeof(box));
                auto* node = private_.find(key(context, box.rect.name));
                if (!node)
                    return EINVAL;
                const auto& r = *static_cast<const Private*>(node->object);
                uint32_t size;
                if (r.storage || !validate_box(r.layout, box, state.transfer.upload_bytes, size))
                    return EINVAL;
                copies[i].encode(box, r.handle, state.transfer.staging);
            }
            auto* words = reinterpret_cast<uint32_t*>(out + batch.uploads * sizeof(PixelCopy));
            const auto count = batch.commands / sizeof(uint32_t);
            if (batch.commands) {
                memcpy(words, wire + batch.uploads * sizeof(tunix_virgl_box), batch.commands);
                if (!translate(context, words, count))
                    return EINVAL;
            }
            if (blit)
                memcpy(words + count, &blit->opcode, TU_VIRGL_SNAPSHOT_BYTES);
            return state.submit(words, count, [&] {
                published = true;
                return publish();
            });
        };
        // A failed state reservation rolls back under the queue lock. Drop
        // that lock before trimming idle images and revalidating the batch.
        // Never retry a command that reached the device.
        auto submit = [&] {
            return driver_.render_virgl(context, state.timeline, sequence, bytes, prepare, result,
                                        synchronous);
        };
        const int error = submit();
        return !published && reclaim(error) ? submit() : error;
    }

    bool translate(uint32_t context, uint32_t* words, size_t count) {
        const uint32_t* invalid = nullptr;
        const bool valid = translate_virgl(
            words, count,
            [&](uint32_t& id, VirglUse use, uint32_t format) {
                auto* node = private_.find(key(context, id));
                if (!node) {
                    auto* shared = names_.find(key(context, id));
                    if (!shared || use != VirglUse::sample)
                        return false;
                    const auto& binding = *static_cast<const Binding*>(shared->object);
                    if (!binding.texture->immutable || binding.layout.rights != TU_RENDER_SAMPLE)
                        return false;
                    id = binding.texture->handle;
                    return true;
                }
                const auto& r = *static_cast<const Private*>(node->object);
                const auto& a = r.layout;
                const bool raw = a.target == buffer;
                // Buffer bindings are hints and may change during
                // orphaning. Only custom query state is host RAM.
                if (use == VirglUse::query) {
                    if (!raw || a.bind != VIRGL_BIND_CUSTOM ||
                        a.width < sizeof(virgl_host_query_state))
                        return false;
                } else if (a.bind == VIRGL_BIND_CUSTOM) {
                    return false;
                } else if (use == VirglUse::surface) {
                    const auto backing = block(a.format), view = block(format);
                    const unsigned bind =
                        backing.depth_stencil ? VIRGL_BIND_DEPTH_STENCIL : VIRGL_BIND_RENDER_TARGET;
                    if (raw || !(a.bind & bind) || view.bytes != backing.bytes ||
                        view.compressed() || view.depth_stencil != backing.depth_stencil)
                        return false;
                } else if (use == VirglUse::sample) {
                    if (!raw && !(a.bind & VIRGL_BIND_SAMPLER_VIEW))
                        return false;
                } else if (use == VirglUse::clear) {
                    if (raw || block(a.format).compressed())
                        return false;
                } else if (use != VirglUse::image && use != VirglUse::copy_source &&
                           use != VirglUse::copy_target && !raw) {
                    return false;
                }
                id = r.handle;
                return true;
            },
            &invalid);
        if (!valid) {
            // Walk only the already validated prefix and only on failure.
            // Report command boundaries, never the client's payload.
            uint32_t previous = 0;
            for (auto* at = words; at < invalid; at += 1 + (previous >> 16))
                previous = *at;
            dprintf(2,
                    "virtio-gpu: refused VirGL op=%u object=%u len=%u context=%u "
                    "word=%zu/%zu previous=%u/%u/%u\n",
                    *invalid & 255, (*invalid >> 8) & 255, *invalid >> 16, context,
                    size_t(invalid - words), count, previous & 255, (previous >> 8) & 255,
                    previous >> 16);
        }
        return valid;
    }

    void disconnect(uint32_t context) {
        while (auto* node = private_.lower_bound(key(context, 0))) {
            if (static_cast<Private*>(node->object)->context != context)
                break;
            release_private(context, uint32_t(node->key));
        }
        while (auto* node = names_.lower_bound(key(context, 0))) {
            auto& entry = *static_cast<Binding*>(node->object);
            if (entry.context != context)
                break;
            drop(context, uint32_t(node->key));
        }
    }

    void retire(uint64_t allocation) {
        if (auto* slot = slots_.find(allocation)) {
            if (!slots_.remove(*slot))
                _exit(1);
            destroy(*static_cast<Slot*>(slot->object));
            return;
        }
        auto* node = textures_.find(allocation);
        if (!node)
            _exit(1);
        auto* texture = static_cast<Texture*>(node->object);
        if (!textures_.remove(*node))
            _exit(1);
        if (texture->producer)
            recycle(*texture);
        else
            destroy(*texture);
    }

    /** Lookup under the render registry lock. For direct scanout the caller
     * pins the leaf through the fenced replacement or output disable. There
     * is no residual sampler view, so last close can return it to the pool. */
    int present_source(int fd, tunix_render_point acquire, RenderView& view, bool& immutable) {
        tunix_render_allocation info{};
        if (const int error = import_image(fd, info))
            return error;
        if (!(info.layout.rights & TU_RENDER_SAMPLE))
            return EPERM;
        auto* node = textures_.find(info.allocation);
        if (!node)
            return ESTALE;
        auto& texture = *static_cast<Texture*>(node->object);
        if ((acquire.context || acquire.sequence) && (texture.written.context != acquire.context ||
                                                      texture.written.sequence != acquire.sequence))
            return ESTALE;
        if (!this->acquire(texture))
            return EIO;
        view = {texture.handle, info.layout.width, info.layout.height, texture.format};
        immutable = texture.immutable;
        return 0;
    }

    int clear(uint32_t context, const tunix_render_request& request) {
        const auto color = request.arguments.clear;
        auto* node = names_.find(key(context, color.name));
        if (!node)
            return ENOENT;
        auto& entry = *static_cast<Binding*>(node->object);
        if (!(entry.layout.rights & TU_RENDER_TARGET))
            return EPERM;
        if (!driver_.render_clear(context, entry.texture->handle, entry.layout, color.bgra))
            _exit(1);
        entry.texture->written = {context, request.sequence};
        return 0;
    }

    int transfer(uint32_t context, const tunix_render_request& req, void* lane, size_t span) {
        const auto& args = req.arguments.transfer;
        const auto rect = args.rect;
        auto* node = names_.find(key(context, rect.name));
        if (!node)
            return ENOENT;
        auto& b = *static_cast<Binding*>(node->object);
        const bool upload = req.operation == TU_RENDER_UPLOAD;
        if (!(b.layout.rights & (upload ? TU_RENDER_TARGET : TU_RENDER_SAMPLE)))
            return EPERM;
        if (!lane || args.reserved || args.offset > span ||
            !contains({b.texture->handle, b.layout.width, b.layout.height},
                      {rect.name, rect.x, rect.y, rect.width, rect.height}))
            return EINVAL;
        const auto pixels = uint64_t(rect.width) * rect.height;
        if (pixels > 4096 / 4 || pixels > (span - args.offset) / 4)
            return EINVAL;
        driver_.render_transfer(context, b.texture->handle, rect,
                                static_cast<char*>(lane) + args.offset, pixels * 4, upload);
        if (upload)
            b.texture->written = {context, req.sequence};
        return 0;
    }

    bool translate(uint32_t context, const tunix_render_blit& args, BlitSubmission& draw,
                   Texture*& destination) {
        auto convert = [](tunix_render_rect r) -> RenderRectangle {
            return {r.name, r.x, r.y, r.width, r.height};
        };
        auto resolve = [&](uint32_t name, RenderAccess access, RenderView& view) {
            auto* node = names_.find(key(context, name));
            if (!node)
                return false;
            const auto& b = *static_cast<Binding*>(node->object);
            if (access == RenderAccess::render_target)
                destination = b.texture;
            else if ((args.acquire.context || args.acquire.sequence) &&
                     (args.acquire.context != b.texture->written.context ||
                      args.acquire.sequence != b.texture->written.sequence))
                return false;
            view = {b.texture->handle, b.layout.width, b.layout.height, b.texture->format};
            return bool(b.layout.rights &
                        (access == RenderAccess::sample ? TU_RENDER_SAMPLE : TU_RENDER_TARGET));
        };
        Header header{};
        header.context = context;
        return encode_blit({convert(args.source), convert(args.destination)}, header, resolve,
                           draw);
    }

    int blit(uint32_t context, const tunix_render_request& packet) {
        BlitSubmission draw{};
        Texture* dst{};
        if (!translate(context, packet.arguments.blit, draw, dst))
            return EINVAL;
        if (!driver_.render_blit(context, draw))
            _exit(1);
        dst->written = {context, packet.sequence};
        return 0;
    }

    int batch(uint32_t context, uint64_t sequence, const char* begin, unsigned count) {
        Texture* destinations[Driver::batch_limit];
        const auto error =
            driver_.render_batch(context, count, [&](unsigned i, BlitSubmission& draw) {
                tunix_render_blit snapshot;
                memcpy(&snapshot, begin + i * sizeof(snapshot), sizeof(snapshot));
                return translate(context, snapshot, draw, destinations[i]);
            });
        if (!error)
            for (unsigned i = 0; i < count; ++i)
                destinations[i]->written = {context, sequence};
        return error;
    }
};
}
