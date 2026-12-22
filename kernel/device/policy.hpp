// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include "tree_internal.hpp"
#include <kernel/device_names.hpp>
#include <kernel/task_resources.hpp>

namespace kernel::devtree {
/// Privately assembled, indexed, then published by one pointer exchange.
/// Readers hold a reference, never the tree lock, across name comparisons.
struct Image {
    task_resource::Ticket row_charge, name_charge;
    OwnedArray<Row> rows;
    OwnedArray<Name> names;
    unsigned references = 1;

    size_t start(uint64_t id) const;
    const Row* find(uint64_t id) const;
    const Row* lookup(Directory, const char*) const;
    long prepare(user::Process&, const tunix_device_control&, bool& settled);
};

class View {
public:
    View();
    ~View();
    View(const View&) = delete;
    View& operator=(const View&) = delete;

    const Image* get() const {
        return image_;
    }

private:
    Image* image_;
};

/// Diff consecutive immutable publications. The publisher pins both images
/// and serializes swaps, but does not hold the device tree spinlock here.
void notify_names(const Image* previous, const Image& published);

long from_fd(user::Process&, int fd, uintptr_t output);
}
