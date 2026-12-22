// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/acpi_ec.hpp>
#if TUNIX_ACPI_HARDWARE
#include <kernel/acpi_runtime.hpp>
#include <kernel/thread.hpp>
#include <kernel/owned_array.hpp>
#include <kernel/wait.hpp>
#include <kernel/clock.hpp>
#include <kernel/debug.hpp>
#include <uacpi/uacpi.h>
#include <uacpi/acpi.h>
#include <uacpi/tables.h>
#include <uacpi/utilities.h>
#include <uacpi/namespace.h>
#include <uacpi/resources.h>
#include <uacpi/opregion.h>
#include <uacpi/event.h>
#include <uacpi/kernel_api.h>

namespace kernel::acpi {
namespace {
// Each namespace EC owns its ports, work item and transaction serialization.
// All handler/queue storage is boot-long, including after a failed transaction.
struct Controller {
    EcProtocol protocol;
    thread::Mutex mutex;
    uacpi_handle data = nullptr, control = nullptr, work = nullptr;
    uacpi_namespace_node* node = nullptr;
    uacpi_namespace_node* gpe_block = nullptr; // Null selects the FADT GPE blocks.
    uint16_t data_port = 0, control_port = 0, gpe = 0;
    uint32_t uid = 0;
    OwnedArray<char> path;
    Controller* next = nullptr;
    bool early = false, bound = false, global_lock = true;
};

constinit Controller boot_controller{};
Controller* controllers;

bool read(void* pointer, bool status, uint8_t& value) {
    auto& c = *static_cast<Controller*>(pointer);
    return uacpi_kernel_io_read8(status ? c.control : c.data, 0, &value) == UACPI_STATUS_OK;
}

bool write(void* pointer, bool command, uint8_t value) {
    auto& c = *static_cast<Controller*>(pointer);
    return uacpi_kernel_io_write8(command ? c.control : c.data, 0, value) == UACPI_STATUS_OK;
}

EcTransport transport(Controller& c) {
    return {&c, read, write, [](void*) { return clock::reference_now(); },
            [](void*) {
                // Also exceeds the interface's one-microsecond IBF assertion
                // interval after writes. No spinlock or IRQ exclusion is held.
                thread::sleep_until(clock::now() + 10000);
            }};
}

struct Guard {
    Controller& c;
    uint32_t sequence = 0;
    bool locked = false, global = false;

    explicit Guard(Controller& value) : c(value) {
        if (c.global_lock) {
            global = uacpi_acquire_global_lock(100, &sequence) == UACPI_STATUS_OK;
            if (!global) {
                return;
            }
        }
        locked = c.mutex.lock();
    }

    ~Guard() {
        if (locked) {
            c.mutex.unlock();
        }
        if (global && uacpi_release_global_lock(sequence) != UACPI_STATUS_OK) {
            debug::panic("acpi-ec", "firmware global-lock release failed");
        }
    }
};

uacpi_status region(uacpi_region_op operation, void* pointer) {
    if (operation == UACPI_REGION_OP_ATTACH) {
        auto& attach = *static_cast<uacpi_region_attach_data*>(pointer);
        auto& c = *static_cast<Controller*>(attach.handler_context);
        uacpi_namespace_node* owner = c.node;
        if (!owner && uacpi_namespace_node_find(nullptr, c.path.data, &owner) != UACPI_STATUS_OK) {
            return UACPI_STATUS_DENIED;
        }
        auto* parent = uacpi_namespace_node_parent(attach.region_node);
        while (parent && parent != owner) {
            parent = uacpi_namespace_node_parent(parent);
        }
        if (!parent || attach.generic_info.base >= 256 ||
            attach.generic_info.length > 256 - attach.generic_info.base) {
            return UACPI_STATUS_DENIED;
        }
        attach.out_region_context = &c;
        return UACPI_STATUS_OK;
    }
    if (operation == UACPI_REGION_OP_DETACH) {
        return UACPI_STATUS_OK;
    }
    if (operation != UACPI_REGION_OP_READ && operation != UACPI_REGION_OP_WRITE) {
        return UACPI_STATUS_DENIED;
    }
    auto& request = *static_cast<uacpi_region_rw_data*>(pointer);
    auto& c = *static_cast<Controller*>(request.region_context);
    Guard guard(c);
    if (!guard.locked || !c.protocol.transfer(transport(c), request.address, request.byte_width,
                                              operation == UACPI_REGION_OP_WRITE, request.value)) {
        // A partial command cannot be safely replayed or resynchronized by
        // discarding input/output bytes. Firmware state and port claims remain.
        reject_hardware_access();
        return UACPI_STATUS_HARDWARE_TIMEOUT;
    }
    return UACPI_STATUS_OK;
}

bool ports(Controller& c, uint64_t data, uint64_t control) {
    if (!data || !control || data > UINT16_MAX || control > UINT16_MAX || data == control ||
        uacpi_kernel_io_map(data, 1, &c.data) != UACPI_STATUS_OK ||
        uacpi_kernel_io_map(control, 1, &c.control) != UACPI_STATUS_OK) {
        return false;
    }
    c.data_port = data;
    c.control_port = control;
    return true;
}

void query_worker(void* pointer) {
    auto& c = *static_cast<Controller*>(pointer);
    for (unsigned count = 0; count < 64; ++count) {
        uint8_t code = 0, status = 0;
        {
            Guard guard(c);
            if (!guard.locked || !read(&c, true, status) ||
                ((status & 0x20) && !c.protocol.query(transport(c), code))) {
                debug::panic("acpi-ec", "query failed; source masked and controller retained");
            }
        }
        if (!(status & 0x20) || !code) {
            if (uacpi_finish_handling_gpe(c.gpe_block, c.gpe) != UACPI_STATUS_OK) {
                debug::panic("acpi-ec", "query completion failed");
            }
            return;
        }
        // Never hold the EC/global lock while AML runs: _Qxx can access EC
        // fields itself. This preallocated uACPI work item participates in the
        // existing transitive drain and remapper pause protocol.
        const char hex[] = "0123456789ABCDEF";
        char name[]{'_', 'Q', hex[code >> 4], hex[code & 15], 0};
        const auto result = uacpi_eval(c.node, name, nullptr, nullptr);
        if (result != UACPI_STATUS_OK && result != UACPI_STATUS_NOT_FOUND) {
            debug::panic("acpi-ec", "query AML failed; source retained masked");
        }
        KLOG(debug, "acpi-ec", "query %s completed", name);
    }
    // A full batch is ordinary backlog. Leave the GPE masked and move to the
    // end of the work queue; the next callback observes whether SCI_EVT cleared.
    uacpi_kernel_schedule_work(UACPI_WORK_GPE_EXECUTION, c.work, query_worker, &c);
}

uacpi_interrupt_ret event(void* pointer, uacpi_namespace_node*, uacpi_u16) {
    auto& c = *static_cast<Controller*>(pointer);
    uacpi_kernel_schedule_work(UACPI_WORK_GPE_EXECUTION, c.work, query_worker, &c);
    return UACPI_INTERRUPT_HANDLED; // Worker owns clear/re-enable after query drain.
}

struct Ports {
    uint16_t values[2]{};
    unsigned count = 0;
    bool valid = true;
};

uacpi_iteration_decision resource(void* context, uacpi_resource* r) {
    auto& p = *static_cast<Ports*>(context);
    if (r->type == UACPI_RESOURCE_TYPE_END_TAG) {
        return UACPI_ITERATION_DECISION_CONTINUE;
    }
    uint64_t base = 0;
    if (r->type == UACPI_RESOURCE_TYPE_IO && r->io.minimum == r->io.maximum &&
        r->io.decode_type == UACPI_DECODE_16 && r->io.length == 1) {
        base = r->io.minimum;
    } else if (r->type == UACPI_RESOURCE_TYPE_FIXED_IO && r->fixed_io.length == 1) {
        base = r->fixed_io.address;
    }
    if (!base || base > UINT16_MAX || p.count == 2) {
        p.valid = false;
        return UACPI_ITERATION_DECISION_BREAK;
    }
    p.values[p.count++] = base;
    return UACPI_ITERATION_DECISION_CONTINUE;
}

// ACPI 12.11 allows either a FADT bit number or {block device, bit number}.
// Preserve the block identity through handler setup and asynchronous completion.
bool event_source(uacpi_namespace_node* node, uacpi_namespace_node*& block, uint16_t& bit) {
    uacpi_object* value = nullptr;
    if (uacpi_eval(node, "_GPE", nullptr, &value) != UACPI_STATUS_OK || !value)
        return false;
    uint64_t number;
    bool valid = uacpi_object_get_integer(value, &number) == UACPI_STATUS_OK;
    if (!valid) {
        uacpi_object_array package;
        valid = uacpi_object_get_package(value, &package) == UACPI_STATUS_OK &&
                package.count == 2 &&
                uacpi_object_resolve_as_aml_namepath(package.objects[0], node, &block) ==
                    UACPI_STATUS_OK &&
                block && uacpi_object_get_integer(package.objects[1], &number) == UACPI_STATUS_OK;
    }
    uacpi_object_unref(value);
    if (!valid || number > UINT16_MAX)
        return false;
    bit = number;
    return true;
}

uacpi_iteration_decision found(void* context, uacpi_namespace_node* node, uacpi_u32) {
    auto& okay = *static_cast<bool*>(context);
    Ports p;
    uint16_t gpe;
    uacpi_namespace_node* block = nullptr;
    uint64_t global = 0;
    auto glk = uacpi_eval_simple_integer(node, "_GLK", &global);
    okay = (glk == UACPI_STATUS_OK || glk == UACPI_STATUS_NOT_FOUND) && global <= 1 &&
           event_source(node, block, gpe) &&
           uacpi_for_each_device_resource(node, "_CRS", resource, &p) == UACPI_STATUS_OK &&
           p.valid && p.count == 2;
    if (!okay) {
        return UACPI_ITERATION_DECISION_BREAK;
    }
    auto* ec = &boot_controller;
    uacpi_namespace_node* early_node = nullptr;
    if (ec->early &&
        uacpi_namespace_node_find(nullptr, ec->path.data, &early_node) != UACPI_STATUS_OK) {
        okay = false;
        return UACPI_ITERATION_DECISION_BREAK;
    }
    if (node != early_node) {
        // Two independent locks must never drive the same command/data port.
        auto overlaps = [&](const Controller& previous) {
            return previous.data_port == p.values[0] || previous.data_port == p.values[1] ||
                   previous.control_port == p.values[0] || previous.control_port == p.values[1];
        };
        okay = !ec->early || !overlaps(*ec);
        for (auto* previous = controllers; previous && okay; previous = previous->next)
            okay = !overlaps(*previous);
        if (!okay)
            return UACPI_ITERATION_DECISION_BREAK;
        auto* backing = memory::allocate(sizeof(Controller), alignof(Controller));
        if (!backing) {
            okay = false;
            return UACPI_ITERATION_DECISION_BREAK;
        }
        ec = new (backing) Controller{};
        ec->next = controllers;
        controllers = ec; // Port and handler callbacks may outlive partial setup.
        okay = ports(*ec, p.values[0], p.values[1]);
    } else {
        // Only the ECDT supplies a numeric UID to reconcile. Namespace-only
        // ECs are identified by node and ports and may have a string _UID.
        uint64_t uid = 0;
        const auto status = uacpi_eval_simple_integer(node, "_UID", &uid);
        okay = (status == UACPI_STATUS_OK || status == UACPI_STATUS_NOT_FOUND) && !ec->bound &&
               ec->data_port == p.values[0] && ec->control_port == p.values[1] &&
               ec->gpe_block == block && ec->gpe == gpe && ec->uid == uid;
    }
    if (!okay)
        return UACPI_ITERATION_DECISION_BREAK;
    auto& c = *ec;
    c.node = node;
    c.gpe_block = block;
    c.gpe = gpe;
    c.global_lock = global;
    c.work = uacpi_kernel_create_work_item();
    okay = c.work &&
           uacpi_install_address_space_handler(node, UACPI_ADDRESS_SPACE_EMBEDDED_CONTROLLER,
                                               region, &c) == UACPI_STATUS_OK &&
           uacpi_install_gpe_handler(c.gpe_block, c.gpe, UACPI_GPE_TRIGGERING_LEVEL, event, &c) ==
               UACPI_STATUS_OK &&
           uacpi_enable_gpe(c.gpe_block, c.gpe) == UACPI_STATUS_OK;
    c.bound = okay;
    if (okay)
        KLOG(info, "acpi-ec", "controller ready ports=%x/%x GPE=%u ECDT=%u", uint64_t(c.data_port),
             uint64_t(c.control_port), uint64_t(c.gpe), uint64_t(c.early));
    return okay ? UACPI_ITERATION_DECISION_CONTINUE : UACPI_ITERATION_DECISION_BREAK;
}
}

bool initialize_early_ec() {
    uacpi_table table;
    const auto result = uacpi_table_find_by_signature("ECDT", &table);
    if (result == UACPI_STATUS_NOT_FOUND) {
        return true;
    }
    if (result != UACPI_STATUS_OK) {
        return false;
    }
    // Early AML has one root OpRegion handler. Additional namespace ECs are
    // matched to their own resources after namespace loading.
    auto& c = boot_controller;
    const auto* e = static_cast<const acpi_ecdt*>(table.ptr);
    const auto gas = [](const acpi_gas& g) {
        return g.address_space_id == UACPI_ADDRESS_SPACE_SYSTEM_IO && g.register_bit_width == 8 &&
               !g.register_bit_offset && g.access_size <= 1;
    };
    bool okay = e->hdr.length > sizeof(*e) && gas(e->ec_control) && gas(e->ec_data) &&
                c.path.allocate(e->hdr.length - sizeof(*e));
    if (okay) {
        const auto bytes = e->hdr.length - sizeof(*e);
        okay = e->ec_id[0] == '\\' && !e->ec_id[bytes - 1];
        for (size_t i = 0; i < bytes; ++i) {
            c.path[i] = e->ec_id[i];
            okay &= i == bytes - 1 || e->ec_id[i] != 0;
        }
        okay = okay && ports(c, e->ec_data.address, e->ec_control.address);
        c.gpe = e->gpe_bit;
        c.uid = e->uid;
    }
    uacpi_table_unref(&table);
    if (okay) {
        c.early = true;
        okay = uacpi_install_address_space_handler(uacpi_namespace_root(),
                                                   UACPI_ADDRESS_SPACE_EMBEDDED_CONTROLLER, region,
                                                   &c) == UACPI_STATUS_OK;
    }
    return okay;
}

bool initialize_namespace_ec() {
    bool okay = true;
    const auto status = uacpi_find_devices("PNP0C09", found, &okay);
    return okay && status == UACPI_STATUS_OK && (!boot_controller.early || boot_controller.bound);
}
}
#else
namespace kernel::acpi {
bool initialize_early_ec() {
    return true;
}

bool initialize_namespace_ec() {
    return true;
}
}
#endif
