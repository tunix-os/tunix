// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include "../../../../data/driver-sdk/include/tunix/driver/render_budget.hpp"
#include "render_commands.hpp"
#include "virgl_batch.hpp"
#include "virgl_state.hpp"
#include "virgl_storage.hpp"
#include <tunix/internal/object_index.hpp>
#include <tunix/virgl.h>
#include <tunix/render_image.h>
#include <sys/ioctl.h>
#include <errno.h>
#include <unistd.h>
#include <new>
#include <stdlib.h>

namespace tunix::display::virtio {
// Driver-owned indices. The render event loop serializes all edits. References
// in queued SCM_RIGHTS messages count as live even after a context disappears.
template <class Driver> class RenderObjects {
    using Index = internal::ObjectIndex;
    using Node = internal::ObjectNode;

    struct Texture {
        Node node;
        uint32_t handle;
        int watch;
        tunix_render_point written;
        bool immutable;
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
    };

    Index private_;
    SurfaceArena windows_;
    bool have_windows_{};
    Index textures_, names_, attached_;
    Driver& driver_;
    tunix::render::RenderBudget budget_;

    static unsigned __int128 key(uint32_t context, uint64_t value) {
        return (static_cast<unsigned __int128>(context) << 64) | value;
    }

    int create_texture(int fd, const tunix_render_allocation& allocation, Texture*& result) {
        auto* texture = static_cast<Texture*>(calloc(1, sizeof(Texture)));
        if (!texture)
            return ENOMEM;
        texture->watch = ioctl(fd, TU_RENDER_WATCH, nullptr);
        const int error =
            texture->watch < 0 ? errno : driver_.render_texture(allocation.layout, texture->handle);
        if (error) {
            if (texture->watch >= 0)
                close(texture->watch);
            free(texture);
            return error;
        }
        if (!textures_.insert(texture->node, allocation.allocation, texture))
            _exit(1);
        result = texture;
        return 0;
    }

public:
    explicit RenderObjects(Driver& driver) : driver_(driver) {}

    tunix::render::RenderBudget& budget() {
        return budget_;
    }

    void report_pressure() const {
        dprintf(2, "virtio-gpu: descriptor pressure private=%zu textures=%zu bindings=%zu\n",
                private_.count(), textures_.count(), names_.count());
    }

    int bind(uint32_t context, uint64_t sequence, uint32_t& issued, int fd, bool create,
             uint32_t& name, int& watch, uint64_t& identity, bool immutable = false) {
        tunix_render_import request{fd, 0, {}};
        if (ioctl(0, TU_RENDER_IMPORT, &request))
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
        entry->leaf = dup(fd);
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
        if (error) {
            close(entry->leaf);
            free(entry);
            return error;
        }
        driver_.render_resource(gpu_cmd::attach_resource, context, texture->handle);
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
        for (unsigned level = 0; level <= a.last_level; ++level) {
            const auto size = mip(a, level);
            // On mipmapped Z16, a host depth clear followed by a texel
            // upload can leave level zero stale at first sample (GFX11).
            // Initialize that level on the same transfer path as its data.
            // Mipmapped images are single-sampled by validate_image().
            const bool upload_base = !level && a.last_level && a.format == VIRGL_FORMAT_Z16_UNORM;
            if (a.target != buffer && !b.compressed() && !upload_base) {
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
        if (const auto error = budget_.acquire(bytes)) {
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
        int error = driver_.render_image(layout, resource->handle, mapped ? context : 0);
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

    int export_private(uint32_t context, uint64_t sequence, uint32_t source_name, int& watch,
                       uint64_t& identity, int& reply) {
        auto* node = private_.find(key(context, source_name));
        if (!node)
            return ENOENT;
        const auto& source = *static_cast<const Private*>(node->object);
        // Only full-color images can become a public presentation leaf.
        if (source.layout.target != plane || source.layout.samples > 1 ||
            !presentable(source.layout.format))
            return EINVAL;
        const auto width = source.layout.width, height = source.layout.height;
        // VirGL owns the physical tiling. Describe the logical pixels only.
        // Stage a sample-only leaf privately and publish it after the blit
        // fence, without ever minting a transferable target for this image.
        const uint64_t pitch = uint64_t(width) * 4;
        uint64_t bytes;
        if (__builtin_mul_overflow(pitch, height, &bytes))
            return EOVERFLOW;
        tunix_render_single image{
            {TU_RENDER_IMAGE_VERSION, sizeof(image), 0, 0, 0, width, height,
             TU_RENDER_ARGB8888, 1, TU_RENDER_MOD_PRIVATE, bytes, TU_RENDER_SAMPLE,
             TU_RENDER_SNAPSHOT, {context, sequence}},
            {0, pitch, bytes}};
        const int leaf = ioctl(0, TU_RENDER_CREATE_IMAGE, &image);
        if (leaf < 0)
            return errno;
        tunix_render_import allocation{leaf, 0, {}};
        Texture* target{};
        int error = ioctl(0, TU_RENDER_IMPORT, &allocation)
                        ? errno
                        : create_texture(leaf, allocation.allocation, target);
        if (!error) {
            watch = target->watch;
            identity = allocation.allocation.allocation;
            // The full blit initializes the texture before a read-only
            // leaf is published. Keep this destination private until then.
            driver_.render_resource(gpu_cmd::attach_resource, context, target->handle);
            RenderBlit region{{1, 0, 0, width, height}, {2, 0, 0, width, height}};
            BlitSubmission draw{};
            Header header{};
            header.context = context;
            auto resolve = [&](uint32_t name, RenderAccess, RenderView& view) {
                view = name == 1 ? RenderView{source.handle, width, height, source.layout.format}
                                 : RenderView{target->handle, width, height};
                return true;
            };
            if (!encode_blit(region, header, resolve, draw) || !driver_.render_blit(context, draw))
                _exit(1);
            driver_.render_resource(gpu_cmd::detach_resource, context, target->handle);
            target->immutable = true;
            target->written = {context, sequence};
            reply = leaf;
        } else {
            close(leaf);
        }
        return error;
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
        if (!direct && state)
            driver_.detach_transfer(state->transfer, r.handle);
        // Query buffers use attached iovecs as authoritative storage. Only
        // ordinary GPU resources can keep a transient pixel window attached.
        return driver_.virgl_transfer(
            context, r.handle, box, direct ? nullptr : static_cast<char*>(lane) + box.offset, bytes,
            upload, direct ? state : nullptr, r.layout.bind != VIRGL_BIND_CUSTOM,
            queued || (direct && !upload) ? req.sequence : 0);
    }

    int virgl(uint32_t context, VirglState& state, uint64_t sequence, const char* wire,
              size_t bytes) {
        if (!bytes || bytes % sizeof(uint32_t) || bytes > TU_RENDER_VIRGL_COMMAND_BYTES)
            return EINVAL;
        return driver_.render_virgl(
            context, state, sequence, wire, bytes, [&](uint32_t* words, size_t count) {
                uint32_t invalid;
                const bool valid = translate_virgl(
                    words, count,
                    [&](uint32_t& id, VirglUse use, uint32_t format) {
                        auto* node = private_.find(key(context, id));
                        if (!node) {
                            auto* shared = names_.find(key(context, id));
                            if (!shared || use != VirglUse::sample)
                                return false;
                            const auto& binding = *static_cast<const Binding*>(shared->object);
                            if (!binding.texture->immutable ||
                                binding.layout.rights != TU_RENDER_SAMPLE)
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
                            const unsigned bind = backing.depth_stencil ? VIRGL_BIND_DEPTH_STENCIL
                                                                        : VIRGL_BIND_RENDER_TARGET;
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
                if (!valid)
                    dprintf(2, "virtio-gpu: refused VirGL op=%u object=%u len=%u\n", invalid & 255,
                            (invalid >> 8) & 255, invalid >> 16);
                return valid;
            });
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
        auto* node = textures_.find(allocation);
        if (!node)
            _exit(1);
        auto* texture = static_cast<Texture*>(node->object);
        driver_.render_resource(gpu_cmd::unref, 0, texture->handle);
        if (!textures_.remove(*node))
            _exit(1);
        close(texture->watch);
        free(texture);
    }

    /** Lookup while holding the render registry lock. The SCM_RIGHTS file
     * pin keeps the texture alive until the caller's sampling fence retires. */
    int present_source(int fd, tunix_render_point acquire, RenderView& view, bool& immutable) {
        tunix_render_import request{fd, 0, {}};
        if (ioctl(0, TU_RENDER_IMPORT, &request))
            return errno;
        const auto& info = request.allocation;
        if (!(info.layout.rights & TU_RENDER_SAMPLE))
            return EPERM;
        auto* node = textures_.find(info.allocation);
        if (!node)
            return ESTALE;
        const auto& texture = *static_cast<const Texture*>(node->object);
        if ((acquire.context || acquire.sequence) && (texture.written.context != acquire.context ||
                                                      texture.written.sequence != acquire.sequence))
            return ESTALE;
        view = {texture.handle, info.layout.width, info.layout.height};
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
            view = {b.texture->handle, b.layout.width, b.layout.height};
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
