// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include "render_budget.hpp"
#include <tunix/render.h>
#include <tunix/internal/object_index.hpp>
#include <errno.h>
#include <stdint.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <unistd.h>

namespace tunix::display::virtio {
/** Account host-side shader and state objects independently of vertex/pixel
 * storage. The command batch owns its tentative ledger edits until the fence.
 * The caller retires this hardware context after any ambiguous device result. */
class VirglState {
    using Index = internal::ObjectIndex;
    using Node = internal::ObjectNode;

    struct Object {
        Node node;
        uint64_t bytes;
    };

    struct Subcontext {
        Node node;
        Index objects;
        uint64_t bytes;
    };

    void release(Object& object) {
        budget_.release(object.bytes);
        free(&object);
    }

    void release(Subcontext& context) {
        while (auto* node = context.objects.lower_bound(0)) {
            context.objects.remove(*node);
            release(*static_cast<Object*>(node->object));
        }
        budget_.release(context.bytes);
        free(&context);
    }

    RenderBudget& budget_;
    Index contexts_;
    Index root_;
    Index* selected_ = &root_;

    /** A change list uses memory only for state that this batch actually
     * edits. Retired subcontexts are one entry even if they own many objects. */
    struct Edit {
        Edit* previous;
        Index* index;
        Node* old;
        Node* added;
        bool context;
    };

    static int insert(Index& index, Node* old, Node* node, void* object, uint64_t key, bool context,
                      Edit*& last) {
        auto* edit = static_cast<Edit*>(malloc(sizeof(Edit)));
        if (!edit)
            return ENOMEM;
        *edit = {last, &index, old, node, context};
        last = edit;
        if (old && !index.remove(*old))
            _exit(1);
        if (node && !index.insert(*node, key, object))
            _exit(1);
        return 0;
    }

    void finish(Edit* last, bool accepted) {
        while (last) {
            auto* edit = last;
            last = edit->previous;
            if (!accepted) {
                if (edit->added && !edit->index->remove(*edit->added))
                    _exit(1);
                if (edit->old &&
                    !edit->index->insert(*edit->old, edit->old->key, edit->old->object))
                    _exit(1);
            }
            auto* retired = accepted ? edit->old : edit->added;
            if (retired) {
                if (edit->context)
                    release(*static_cast<Subcontext*>(retired->object));
                else
                    release(*static_cast<Object*>(retired->object));
            }
            free(edit);
        }
    }

    template <class T> int prepare(T*& object, uint64_t bytes) {
        object = static_cast<T*>(calloc(1, sizeof(T)));
        if (!object)
            return ENOMEM;
        if (const auto error = budget_.acquire(bytes)) {
            free(object);
            return error;
        }
        object->bytes = bytes;
        return 0;
    }

    int record(const uint32_t* command, unsigned length, Edit*& edits) {
        const unsigned opcode = command[0] & 255;
        if (opcode == 1 || opcode == 3) {
            const unsigned type = (command[0] >> 8) & 255;
            const uint64_t key = (uint64_t(type) << 32) | command[1];
            auto* old = selected_->find(key);
            if (opcode == 3)
                return old ? insert(*selected_, old, nullptr, nullptr, key, false, edits) : 0;
            // Account one page of host bookkeeping and the submitted state.
            // IDs can be reused once the previous object is replaced/retired.
            Object* object{};
            if (auto error = prepare(object, 4096 + sizeof(Object) + size_t(length) * 4))
                return error;
            if (auto error = insert(*selected_, old, &object->node, object, key, false, edits)) {
                release(*object);
                return error;
            }
        } else if (opcode >= 28 && opcode <= 30) {
            const auto key = command[1];
            auto* node = contexts_.find(key);
            auto* selected = node ? static_cast<Subcontext*>(node->object) : nullptr;
            if (opcode == 29) {
                if (node)
                    return EINVAL;
                if (auto error = prepare(selected, 4096 + sizeof(Subcontext)))
                    return error;
                if (auto error =
                        insert(contexts_, nullptr, &selected->node, selected, key, true, edits)) {
                    release(*selected);
                    return error;
                }
                selected_ = &selected->objects;
            } else if (opcode == 28) {
                if (!key)
                    selected_ = &root_;
                else if (selected)
                    selected_ = &selected->objects;
                else
                    return EINVAL;
            } else if (selected) {
                if (auto error = insert(contexts_, node, nullptr, nullptr, key, true, edits))
                    return error;
                if (selected_ == &selected->objects)
                    selected_ = &root_;
            }
        }
        return 0;
    }

public:
    explicit VirglState(RenderBudget& budget) : budget_(budget) {}

    /** Call only after structural validation. publish receives one prepared
     * command stream and returns the device completion status. */
    template <class Publish> int submit(const uint32_t* words, size_t count, Publish publish) {
        Edit* edits = nullptr;
        auto* previous = selected_;
        int error = 0;
        while (count) {
            const unsigned length = *words >> 16;
            error = record(words, length, edits);
            if (error)
                break;
            words += length + 1;
            count -= length + 1;
        }
        if (!error)
            error = publish();
        finish(edits, !error);
        if (error)
            selected_ = previous;
        return error;
    }

    ~VirglState() {
        while (auto* node = contexts_.lower_bound(0)) {
            contexts_.remove(*node);
            release(*static_cast<Subcontext*>(node->object));
        }
        while (auto* node = root_.lower_bound(0)) {
            root_.remove(*node);
            release(*static_cast<Object*>(node->object));
        }
    }
};
}
