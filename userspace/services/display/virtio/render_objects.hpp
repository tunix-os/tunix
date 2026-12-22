// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include "render_budget.hpp"
#include "render_commands.hpp"
#include "virgl_batch.hpp"
#include "virgl_state.hpp"
#include <tunix/internal/object_index.hpp>
#include <tunix/render.h>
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
        Node node, by_allocation;
        uint32_t name, context;
        Texture* texture;
        int leaf;
        tunix_render_layout layout;
    };

    struct Private {
        Node node;
        uint32_t handle, context;
        uint64_t bytes;
        tunix_virgl_resource layout;
    };

    Index private_;
    Index textures_, names_, attached_;
    Driver& driver_;
    RenderBudget budget_;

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

    RenderBudget& budget() {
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
        if (attached_.find(key(context, info.allocation)))
            return EEXIST;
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
        driver_.render_resource(0x202, context, texture->handle);
        if (create) {
            if (!driver_.render_clear(context, texture->handle, info.layout))
                _exit(1);
            texture->written = {context, sequence};
        }
        entry->context = context;
        entry->name = name = ++issued;
        entry->texture = texture;
        entry->layout = info.layout;
        if (!names_.insert(entry->node, key(context, name), entry) ||
            !attached_.insert(entry->by_allocation, key(context, info.allocation), entry))
            _exit(1);
        return 0;
    }

    int drop(uint32_t context, uint32_t name) {
        auto* node = names_.find(key(context, name));
        if (!node)
            return ENOENT;
        auto* entry = static_cast<Binding*>(node->object);
        driver_.render_resource(0x203, context, entry->texture->handle);
        if (!names_.remove(entry->node) || !attached_.remove(entry->by_allocation))
            _exit(1);
        close(entry->leaf);
        free(entry);
        return 0;
    }

    int create_private(uint32_t context, uint32_t& issued, const tunix_virgl_resource& layout,
                       uint32_t& name) {
        const bool buffer = layout.target == 0;
        const unsigned depth_bytes = buffer ? 0 : virgl_depth_bytes(layout.format);
        // Size and charge the checked immutable layout. VirGL clients may
        // request a sampler bind on depth images, but only surface use below.
        constexpr unsigned buffer_binds = 16 | 32 | 64 | (1u << 17);
        constexpr unsigned texture_binds = 2 | 8;
        constexpr unsigned depth_binds = 1 | 8;
        const unsigned binds = buffer ? buffer_binds : depth_bytes ? depth_binds : texture_binds;
        if (layout.reserved || !layout.width || !layout.height || (layout.bind & ~binds))
            return EINVAL;
        const unsigned color = virgl_color_bytes(layout.format);
        if (buffer ? (layout.height != 1 || !layout.format)
                   : (layout.target != 2 || (depth_bytes ? !(layout.bind & 1) : !color)))
            return EINVAL;
        uint64_t bytes = uint64_t(layout.width) * layout.height;
        const unsigned pixel_bytes = buffer ? 1 : depth_bytes ? depth_bytes : color;
        if (bytes >= UINT32_MAX / pixel_bytes || issued == UINT32_MAX)
            return EOVERFLOW;
        bytes = bytes * pixel_bytes + sizeof(Private);
        auto* resource = static_cast<Private*>(calloc(1, sizeof(Private)));
        if (!resource)
            return ENOMEM;
        if (const auto error = budget_.acquire(bytes)) {
            free(resource);
            return error;
        }
        int error = driver_.render_image(layout, resource->handle);
        if (!error) {
            driver_.render_resource(0x202, context, resource->handle);
            if (buffer) {
                error =
                    driver_.virgl_transfer(context, resource->handle, {0, 0, 0, layout.width, 1}, 0,
                                           nullptr, layout.width, true);
            } else if (!driver_.render_clear(context, resource->handle,
                                             {layout.width, layout.height, TU_RENDER_TARGET, 0})) {
                _exit(1);
            }
            if (error) {
                driver_.render_resource(0x203, context, resource->handle);
                driver_.render_resource(0x102, 0, resource->handle);
            }
        }
        if (error) {
            budget_.release(bytes);
            free(resource);
            return error;
        }
        resource->context = context;
        resource->layout = layout;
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
        if (source.layout.target != 2 || virgl_color_bytes(source.layout.format) != 4)
            return EINVAL;
        const auto width = source.layout.width, height = source.layout.height;
        tunix_render_layout layout{width, height, TU_RENDER_SAMPLE | TU_RENDER_TARGET, 0};
        const int write_leaf = ioctl(0, TU_RENDER_CREATE, &layout);
        if (write_leaf < 0)
            return errno;
        tunix_render_import allocation{write_leaf, 0, {}};
        Texture* target{};
        int error = ioctl(0, TU_RENDER_IMPORT, &allocation)
                        ? errno
                        : create_texture(write_leaf, allocation.allocation, target);
        if (!error) {
            watch = target->watch;
            identity = allocation.allocation.allocation;
            // The full blit initializes the texture before a read-only
            // leaf is published. Keep this destination private until then.
            driver_.render_resource(0x202, context, target->handle);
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
            driver_.render_resource(0x203, context, target->handle);
            target->immutable = true;
            target->written = {context, sequence};
            unsigned rights = TU_RENDER_SAMPLE;
            reply = ioctl(write_leaf, TU_RENDER_DERIVE, &rights);
            if (reply < 0)
                error = errno;
        }
        close(write_leaf);
        return error;
    }

    int release_private(uint32_t context, uint32_t name) {
        auto* node = private_.find(key(context, name));
        if (!node)
            return drop(context, name);
        auto* resource = static_cast<Private*>(node->object);
        driver_.render_resource(0x203, context, resource->handle);
        driver_.render_resource(0x102, 0, resource->handle);
        if (!private_.remove(*node))
            _exit(1);
        budget_.release(resource->bytes);
        free(resource);
        return 0;
    }

    int import_private(uint32_t context, uint32_t& issued, int fd, uint32_t& name) {
        int unused_watch = -1;
        uint64_t unused_identity{};
        return bind(context, 0, issued, fd, false, name, unused_watch, unused_identity, true);
    }

    int transfer_private(uint32_t context, const tunix_render_request& req, void* lane,
                         size_t span) {
        const auto& args = req.arguments.virgl_transfer;
        const auto rect = args.rect;
        const auto* node = private_.find(key(context, rect.name));
        if (!node)
            return ENOENT;
        const auto& r = *static_cast<const Private*>(node->object);
        if (r.layout.target == 2 && virgl_depth_bytes(r.layout.format))
            return EINVAL;
        if (args.offset > span || !contains({r.handle, r.layout.width, r.layout.height},
                                            {rect.name, rect.x, rect.y, rect.width, rect.height}))
            return EINVAL;
        const bool buffer = r.layout.target == 0;
        const uint64_t row =
            uint64_t(rect.width) * (buffer ? 1 : virgl_color_bytes(r.layout.format));
        if ((!buffer && args.stride < row) || (buffer && args.stride))
            return EINVAL;
        const uint64_t bytes = (rect.height - 1) * uint64_t(args.stride) + row;
        if (bytes > span - args.offset || bytes >= UINT32_MAX)
            return EINVAL;
        return driver_.virgl_transfer(context, r.handle, rect, args.stride,
                                      static_cast<char*>(lane) + args.offset, bytes,
                                      req.operation == TU_RENDER_VIRGL_UPLOAD);
    }

    int virgl(uint32_t context, VirglState& state, const char* wire, size_t bytes) {
        if (!bytes || bytes % sizeof(uint32_t) || bytes > TU_RENDER_VIRGL_COMMAND_BYTES)
            return EINVAL;
        return driver_.render_virgl(
            context, state, wire, bytes, [&](uint32_t* words, size_t count) {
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
                        if (use == VirglUse::surface) {
                            const unsigned bind = virgl_depth_bytes(r.layout.format) ? 1 : 2;
                            if (r.layout.target != 2 || !(r.layout.bind & bind) ||
                                format != r.layout.format)
                                return false;
                        } else if (use == VirglUse::sample) {
                            constexpr unsigned bind = 8;
                            if (virgl_depth_bytes(r.layout.format))
                                return false;
                            if (r.layout.target != 2 || !(r.layout.bind & bind))
                                return false;
                        } else if (r.layout.target != 0) {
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
            drop(context, entry.name);
        }
    }

    void retire(uint64_t allocation) {
        auto* node = textures_.find(allocation);
        if (!node)
            _exit(1);
        auto* texture = static_cast<Texture*>(node->object);
        driver_.render_resource(0x102, 0, texture->handle);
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
