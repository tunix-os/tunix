// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/acpi_namespace.hpp>
#include <kernel/acpi_runtime.hpp>
#include <kernel/acpi_ec.hpp>
#include <kernel/acpi.hpp>
#if TUNIX_ACPI_NAMESPACE
#include <kernel/virtual_memory.hpp>
#include <kernel/device_ownership.hpp>
#include <kernel/acpi_resources.hpp>
#include <kernel/heap.hpp>
#include <kernel/clock.hpp>
#include <kernel/wait.hpp>
#include <kernel/console.hpp>
#include <kernel/debug.hpp>
#include <kernel/irq_state.hpp>
#include <kernel/x86_io.hpp>
#include <uacpi/uacpi.h>
#include <uacpi/resources.h>
#include <uacpi/utilities.h>
#include <uacpi/helpers.h>
#include <uacpi/opregion.h>
#include <new>

namespace {
using namespace kernel;

// Boot initializes the interpreter before publishing runtime entry. Allocation
// accounting is atomic; table mappings have a separate sleeping lock. A live
// runtime is boot-owned until reboot and is never reset beneath an evaluator.

struct alignas(16) Allocation {
    size_t bytes;
};

struct Map {
    Map* next;
    void* pointer;
    size_t bytes;
    memory::DeviceMapping live{};
};

Map* maps;
size_t charged, peak;
bool failed, completed;
bool live;
thread::Mutex map_mutex;
SpinLock evaluation_lock;
size_t evaluations;
bool admission_closed;

bool failure() {
    return __atomic_load_n(&failed, __ATOMIC_ACQUIRE);
}

void fail() {
    __atomic_store_n(&failed, true, __ATOMIC_RELEASE);
}

struct MapGuard {
    MapGuard() {
        if (!map_mutex.lock()) {
            debug::panic("aml", "mapping lock failed");
        }
    }

    ~MapGuard() {
        map_mutex.unlock();
    }
};

constinit acpi::NamespaceRoots result{};

uacpi_status deny() {
    fail();
    return UACPI_STATUS_DENIED;
}

bool copy(uint64_t address, void* out, size_t bytes) {
    const auto rsdp = memory::boot_information().acpi_rsdp();
    const auto physical = reinterpret_cast<uintptr_t>(rsdp.data) - memory::direct_base;
    auto* destination = static_cast<uint8_t*>(out);
    if (address >= physical && address - physical < rsdp.size) {
        // uACPI maps the 36-byte revision-2 structure even for a 20-byte
        // revision-0 Multiboot tag. Pad only that known legacy representation;
        // never read past the bootloader's copied bytes.
        const size_t extent = rsdp.size == 20 && rsdp.data[15] < 2 ? 36 : rsdp.size;
        if (bytes > extent - (address - physical)) {
            return false;
        }
        for (size_t i = 0; i < bytes; ++i) {
            const size_t offset = address - physical + i;
            destination[i] = offset < rsdp.size ? rsdp.data[offset] : 0;
        }
        return true;
    }
    if (bytes > UINT64_MAX - address) {
        return false;
    }
    while (bytes) {
        const size_t chunk = bytes < 4096 ? bytes : 4096;
        if (!memory::copy_firmware(memory::boot_information(), {address}, destination, chunk)) {
            return false;
        }
        destination += chunk;
        address += chunk;
        bytes -= chunk;
    }
    return true;
}

struct Semaphore {
    uint32_t units;
    thread::WaitQueue waiters;

    static bool take(void* pointer) {
        auto& self = *static_cast<Semaphore*>(pointer);
        auto units = __atomic_load_n(&self.units, __ATOMIC_RELAXED);
        while (units) {
            if (__atomic_compare_exchange_n(&self.units, &units, units - 1, false, __ATOMIC_ACQUIRE,
                                            __ATOMIC_RELAXED)) {
                return true;
            }
        }
        return false;
    }
};

uint64_t deadline(uint64_t milliseconds) {
    const auto now = clock::now();
    return milliseconds > (UINT64_MAX - now) / 1000000 ? UINT64_MAX : now + milliseconds * 1000000;
}

uacpi_iteration_decision resource(void* context, uacpi_resource* descriptor) {
    auto& root = *static_cast<acpi::NamespaceRoot*>(context);
    if (!acpi::append_root_resource(root, *descriptor)) {
        KLOG(error, "aml", "unsupported or invalid root resource type=%u",
             uint64_t(descriptor->type));
        fail();
        return UACPI_ITERATION_DECISION_BREAK;
    }
    return UACPI_ITERATION_DECISION_CONTINUE;
}

bool integer(uacpi_namespace_node* node, const char* name, uint64_t& value) {
    value = 0;
    const auto status = uacpi_eval_simple_integer(node, name, &value);
    return status == UACPI_STATUS_OK || status == UACPI_STATUS_NOT_FOUND;
}

// PCI host bridge UUID, revision 1, three DWORDs. Query only: advertise no
// optional services and request no native control until those drivers exist.
bool query_osc(uacpi_namespace_node* node, const char* path) {
    const uint8_t uuid[]{0x5b, 0x4d, 0xdb, 0x33, 0xf7, 0x1f, 0x1c, 0x40,
                         0x96, 0x57, 0x74, 0x41, 0xc0, 0x3d, 0xd7, 0x66};
    uint8_t capabilities[12]{1};
    uacpi_object* objects[]{
        uacpi_object_create_buffer({{.const_bytes = uuid}, sizeof(uuid)}),
        uacpi_object_create_integer(1), uacpi_object_create_integer(3),
        uacpi_object_create_buffer({{.bytes = capabilities}, sizeof(capabilities)})};
    bool allocated = true;
    for (auto* object : objects) {
        allocated &= object != nullptr;
    }
    uacpi_object* output = nullptr;
    uacpi_object_array args{objects, 4};
    const auto status =
        allocated ? uacpi_eval(node, "_OSC", &args, &output) : UACPI_STATUS_OUT_OF_MEMORY;
    bool valid = status == UACPI_STATUS_NOT_FOUND;
    if (status == UACPI_STATUS_OK) {
        uacpi_data_view view{};
        valid = uacpi_object_get_buffer(output, &view) == UACPI_STATUS_OK && view.length == 12;
        if (valid) {
            // Unknown status bits or any unsolicited control are not authority.
            valid = (view.bytes[0] & ~1u) == 0;
            for (size_t i = 1; i < 12; ++i) {
                valid &= view.bytes[i] == 0;
            }
        }
    }
    uacpi_object_unref(output);
    for (auto* object : objects) {
        uacpi_object_unref(object);
    }
    KLOG(info, "acpi", "root %s _OSC=%s native-control=0 firmware retains services", path,
         status == UACPI_STATUS_NOT_FOUND ? "absent"
         : valid                          ? "query-only"
                                          : "rejected");
    return valid;
}

uacpi_iteration_decision reserve_resource(void*, uacpi_resource* descriptor) {
    acpi::NamespaceRoot resources{};
    if (!acpi::append_root_resource(resources, *descriptor)) {
        // IRQ/DMA remain firmware/kernel owned; no PCI INTx or ISA DMA grants.
        if (descriptor->type == UACPI_RESOURCE_TYPE_IRQ ||
            descriptor->type == UACPI_RESOURCE_TYPE_EXTENDED_IRQ ||
            descriptor->type == UACPI_RESOURCE_TYPE_DMA) {
            return UACPI_ITERATION_DECISION_CONTINUE;
        }
        KLOG(error, "acpi", "unsupported system reservation descriptor=%u",
             uint64_t(descriptor->type));
        fail();
        return UACPI_ITERATION_DECISION_BREAK;
    }
    for (size_t i = 0; i < resources.window_count; ++i) {
        const auto& window = resources.windows[i];
        // PNP0C01/02 describe system reservations, never allocatable routing
        // apertures, even when firmware labels an address descriptor Producer.
        if (window.space == acpi::ResourceSpace::bus ||
            !device::reserve_ownership({static_cast<device::SpaceKind>(window.space), 0},
                                       window.range, 0)) {
            KLOG(error, "acpi", "invalid system reservation space=%u producer=%u begin=%x end=%x",
                 uint64_t(window.space), uint64_t(window.producer), window.range.begin,
                 window.range.end);
            fail();
            return UACPI_ITERATION_DECISION_BREAK;
        }
    }
    return UACPI_ITERATION_DECISION_CONTINUE;
}

uacpi_iteration_decision reserve_system_device(void*, uacpi_namespace_node* node, uacpi_u32) {
    const auto system_id = [](const uacpi_id_string& id) {
        if (id.size != 8 || (id.value[6] != '1' && id.value[6] != '2')) {
            return false;
        }
        const char* expected = "PNP0C0";
        for (unsigned i = 0; i < 6; ++i) {
            if (id.value[i] != expected[i]) {
                return false;
            }
        }
        return true;
    };
    uacpi_id_string* hid = nullptr;
    auto status = uacpi_eval_hid(node, &hid);
    bool system = status == UACPI_STATUS_OK && system_id(*hid);
    bool valid = status == UACPI_STATUS_OK || status == UACPI_STATUS_NOT_FOUND;
    uacpi_free_id_string(hid);
    if (valid && !system) {
        uacpi_pnp_id_list* ids = nullptr;
        status = uacpi_eval_cid(node, &ids);
        valid = status == UACPI_STATUS_OK || status == UACPI_STATUS_NOT_FOUND;
        if (status == UACPI_STATUS_OK) {
            for (size_t i = 0; i < ids->num_ids; ++i) {
                system |= system_id(ids->ids[i]);
            }
        }
        uacpi_free_pnp_id_list(ids);
    }
    if (!valid) {
        fail();
        return UACPI_ITERATION_DECISION_BREAK;
    }
    if (!system) {
        return UACPI_ITERATION_DECISION_CONTINUE;
    }
    uint32_t flags;
    if (uacpi_eval_sta(node, &flags) != UACPI_STATUS_OK) {
        fail();
        return UACPI_ITERATION_DECISION_BREAK;
    }
    if (!(flags & (1u | 8u))) {
        return UACPI_ITERATION_DECISION_NEXT_PEER;
    }
    status = uacpi_for_each_device_resource(node, "_CRS", reserve_resource, nullptr);
    if (status != UACPI_STATUS_OK && status != UACPI_STATUS_NOT_FOUND) {
        fail();
    }
    return failure() ? UACPI_ITERATION_DECISION_BREAK : UACPI_ITERATION_DECISION_CONTINUE;
}

uacpi_iteration_decision root(void* context, uacpi_namespace_node* node, uacpi_u32) {
    if (!result.roots.ensure(result.count + 1)) {
        fail();
        return UACPI_ITERATION_DECISION_BREAK;
    }
    auto& entry = result.roots[result.count];
    entry.status = *static_cast<uint32_t*>(context);
    uint64_t segment, base;
    if (!integer(node, "_SEG", segment) || !integer(node, "_BBN", base) || segment > UINT16_MAX ||
        base > UINT8_MAX) {
        fail();
        return UACPI_ITERATION_DECISION_BREAK;
    }
    const char* path = uacpi_namespace_node_generate_absolute_path(node);
    if (!path) {
        fail();
        return UACPI_ITERATION_DECISION_BREAK;
    }
    size_t bytes = 1;
    while (path[bytes - 1])
        ++bytes;
    const bool fits = entry.path.allocate(bytes);
    if (fits)
        for (size_t i = 0; i < bytes; ++i)
            entry.path[i] = path[i];
    KLOG(debug, "acpi", "root resources path=%s", path);
    uacpi_free_absolute_path(path);
    if (!fits ||
        uacpi_for_each_device_resource(node, "_CRS", resource, &entry) != UACPI_STATUS_OK ||
        failure()) {
        fail();
        return UACPI_ITERATION_DECISION_BREAK;
    }
    if (!acpi::finish_root(entry, segment, base, result)) {
        fail();
        return UACPI_ITERATION_DECISION_BREAK;
    }
    if (TUNIX_ACPI_HARDWARE) {
        for (size_t j = 0; j < entry.window_count; ++j) {
            const auto& w = entry.windows[j];
            if (!w.producer && !device::reserve_ownership(
                                   {static_cast<device::SpaceKind>(w.space), 0}, w.range, 0)) {
                fail();
            }
        }
        if (!query_osc(node, entry.path.data)) {
            fail();
        }
    }
    ++result.count;
    return UACPI_ITERATION_DECISION_CONTINUE;
}

bool root_id(const uacpi_id_string& id) {
    if (id.size != 8) {
        return false;
    }
    const char* pcie = "PNP0A08";
    const char* pci = "PNP0A03";
    bool a = true, b = true;
    for (size_t i = 0; i < 8; ++i) {
        a &= id.value[i] == pcie[i];
        b &= id.value[i] == pci[i];
    }
    return a || b;
}

uacpi_iteration_decision visit(void*, uacpi_namespace_node* node, uacpi_u32 depth) {
    // The convenience find_devices API skips failed _HID/_CID/_STA evaluations.
    // Missing is normal; an evaluation error must not hide a physical root.
    uacpi_id_string* hid = nullptr;
    uacpi_pnp_id_list* cid = nullptr;
    auto status = uacpi_eval_hid(node, &hid);
    bool matches = status == UACPI_STATUS_OK && root_id(*hid);
    bool valid = status == UACPI_STATUS_OK || status == UACPI_STATUS_NOT_FOUND;
    uacpi_free_id_string(hid);
    if (valid && !matches) {
        status = uacpi_eval_cid(node, &cid);
        valid = status == UACPI_STATUS_OK || status == UACPI_STATUS_NOT_FOUND;
        if (status == UACPI_STATUS_OK) {
            for (size_t i = 0; i < cid->num_ids; ++i) {
                matches |= root_id(cid->ids[i]);
            }
        }
        uacpi_free_pnp_id_list(cid);
    }
    if (!valid || failure()) {
        fail();
        return UACPI_ITERATION_DECISION_BREAK;
    }
    if (!matches) {
        return UACPI_ITERATION_DECISION_CONTINUE;
    }
    uint32_t flags;
    if (uacpi_eval_sta(node, &flags) != UACPI_STATUS_OK || failure()) {
        fail();
        return UACPI_ITERATION_DECISION_BREAK;
    }
    // Discovery records functioning/present roots only. Enabled/ownership bits
    // are not inferred; this snapshot is not assignment eligibility evidence.
    if (!(flags & (1u | 8u))) {
        return UACPI_ITERATION_DECISION_NEXT_PEER;
    }
    return root(&flags, node, depth);
}

void discover_worker(void*) {
    // Phase names survive a failed interpreter call without allocating or
    // touching firmware again. Debug begins also identify a stalled call.
    const char* phase = "runtime-workers";
    auto enter = [&](const char* name) {
        phase = name;
        KLOG(debug, "acpi", "initialization phase=%s", phase);
    };
    if (TUNIX_ACPI_RUNTIME && !acpi::start_runtime_work()) {
        fail();
        return;
    }
    enter("tables-and-registers");
    auto status =
        uacpi_initialize(UACPI_FLAG_NO_ACPI_MODE | UACPI_FLAG_BAD_CSUM_FATAL |
                         UACPI_FLAG_BAD_TBL_SIGNATURE_FATAL | UACPI_FLAG_PROACTIVE_TBL_CSUM);
#if TUNIX_ACPI_HARDWARE
    if (status == UACPI_STATUS_OK && !failure()) {
        enter("acpi-mode");
        status = uacpi_enter_acpi_mode();
    }
#endif
    if (status == UACPI_STATUS_OK && !failure()) {
        enter("early-ec");
        if (!acpi::initialize_early_ec()) {
            fail();
        } else {
            enter("namespace-load");
            status = uacpi_namespace_load();
        }
    }
#if TUNIX_ACPI_HARDWARE
    if (status == UACPI_STATUS_OK && !failure()) {
        enter("events-and-namespace-ec");
        if (!acpi::initialize_runtime_events() || !acpi::initialize_namespace_ec()) {
            fail();
        } else {
            enter("namespace-initialize");
            status = uacpi_namespace_initialize();
            if (status == UACPI_STATUS_OK) {
                enter("interrupt-model");
                status = uacpi_set_interrupt_model(UACPI_INTERRUPT_MODEL_IOAPIC);
            }
        }
    }
    if (status == UACPI_STATUS_OK && !failure()) {
        KLOG(info, "acpi", "ACPI mode and namespace initialization complete");
    }
#endif
    if (status == UACPI_STATUS_OK && !failure()) {
        enter("pci-roots");
        status =
            uacpi_namespace_for_each_child(uacpi_namespace_root(), visit, nullptr,
                                           UACPI_OBJECT_DEVICE_BIT, UACPI_MAX_DEPTH_ANY, nullptr);
    }
    if (TUNIX_ACPI_HARDWARE && status == UACPI_STATUS_OK && !failure()) {
        enter("system-resources");
        status =
            uacpi_namespace_for_each_child(uacpi_namespace_root(), reserve_system_device, nullptr,
                                           UACPI_OBJECT_DEVICE_BIT, UACPI_MAX_DEPTH_ANY, nullptr);
        KLOG(info, "acpi", "firmware resource reservations=%u",
             uint64_t(device::ownership_reservations()));
    }
    if (TUNIX_ACPI_HARDWARE && status == UACPI_STATUS_OK && !failure()) {
        enter("event-finalization");
        if (!acpi::finalize_runtime_events()) {
            fail();
        }
    }
    const bool ok = status == UACPI_STATUS_OK && !failure() && result.count;
    KLOG(debug, "aml", "namespace query status=%s accepted=%u roots=%u peak-bytes=%u",
         uacpi_status_to_string(status), uint64_t(ok), uint64_t(result.count),
         uint64_t(__atomic_load_n(&peak, __ATOMIC_ACQUIRE)));
    if (!ok) {
        KLOG(error, "acpi", "initialization failed phase=%s status=%s adapter-failure=%u roots=%u",
             phase, uacpi_status_to_string(status), uint64_t(failure()), uint64_t(result.count));
    }
    if (ok && TUNIX_ACPI_RUNTIME) {
        __atomic_store_n(&live, true, __ATOMIC_RELEASE);
        completed = true;
        if (TUNIX_ACPI_RUNTIME_TEST && !acpi::runtime_self_test()) {
            debug::panic("acpi", "runtime lifecycle self-test failed");
        }
        KLOG(info, "acpi", "runtime retained profile=%s bytes=%u pending=%u",
             TUNIX_ACPI_HARDWARE ? "hardware" : "discovery",
             uint64_t(__atomic_load_n(&charged, __ATOMIC_ACQUIRE)), acpi::runtime_work_pending());
        return;
    }
    if (TUNIX_ACPI_HARDWARE) {
        // Hardware writes cannot be undone by resetting the interpreter. Keep
        // all ownership/storage and stop before publishing a usable platform.
        debug::panic("acpi", "initialization failed; firmware state retained");
    }
    uacpi_state_reset();
    if (TUNIX_ACPI_RUNTIME) {
        acpi::stop_runtime_work();
    }
    size_t retained_maps = 0;
    for (auto* map = maps; map; map = map->next)
        ++retained_maps;
    if (retained_maps)
        fail();
    KLOG(debug, "aml", "interpreter cleanup bytes=%u mappings=%u", uint64_t(charged),
         uint64_t(retained_maps));
    if (charged) {
        fail();
    }
    completed = ok && !failure();
    if (!completed) {
        result = {};
    }
}
}

// Discovery rejects OpRegions before any hardware access. The staged hardware
// profile reuses upstream handlers through the explicit live register adapters;
// ordinary table mappings remain independent immutable snapshots.
namespace {
uacpi_status query_region(uacpi_region_op operation, void* data) {
    if (operation == UACPI_REGION_OP_ATTACH) {
        static_cast<uacpi_region_attach_data*>(data)->out_region_context = nullptr;
        return UACPI_STATUS_OK;
    }
    if (operation == UACPI_REGION_OP_DETACH) {
        return UACPI_STATUS_OK;
    }
    KLOG(error, "aml", "operation region access denied by current profile");
    return deny();
}
}

extern "C" {
// Pinned internal C integration point; its internal header is not C++ compatible.
uacpi_status uacpi_install_address_space_handler_with_flags(uacpi_namespace_node*,
                                                            uacpi_address_space,
                                                            uacpi_region_handler, uacpi_handle,
                                                            uacpi_u16);
void tunix_acpi_install_builtin_handlers();
uacpi_status tunix_acpi_memory_region(uacpi_region_op, uacpi_handle);

uacpi_status tunix_acpi_install_builtin_handler(uacpi_namespace_node* node,
                                                uacpi_address_space space,
                                                uacpi_region_handler handler, uacpi_handle context,
                                                uacpi_u16 flags) {
    // DataTableRegion needs a live physical table view. Never silently apply
    // firmware stores to our private immutable discovery copies.
    if (space == UACPI_ADDRESS_SPACE_TABLE_DATA) {
        handler = query_region;
        context = nullptr;
    }
    if (space == UACPI_ADDRESS_SPACE_SYSTEM_MEMORY) {
        // The pinned built-in memory handler has no private handler context.
        // Keep its entry point boot-long so ordinary RAM/MMIO still delegates
        // to upstream while ECAM aliases use our checked PCI callbacks.
        static uacpi_region_handler memory_handler;
        if (context || (memory_handler && memory_handler != handler)) {
            return UACPI_STATUS_INVALID_ARGUMENT;
        }
        memory_handler = handler;
        handler = tunix_acpi_memory_region;
        context = &memory_handler;
    }
    return uacpi_install_address_space_handler_with_flags(node, space, handler, context, flags);
}

void uacpi_install_default_address_space_handlers() {
    if (TUNIX_ACPI_HARDWARE) {
        tunix_acpi_install_builtin_handlers();
        return;
    }
    constexpr uacpi_address_space spaces[] = {
        UACPI_ADDRESS_SPACE_SYSTEM_MEMORY, UACPI_ADDRESS_SPACE_SYSTEM_IO,
        UACPI_ADDRESS_SPACE_PCI_CONFIG, UACPI_ADDRESS_SPACE_TABLE_DATA};
    for (const auto space : spaces) {
        if (uacpi_install_address_space_handler(uacpi_namespace_root(), space, query_region,
                                                nullptr) != UACPI_STATUS_OK) {
            fail();
        }
    }
}

void* uacpi_kernel_alloc(uacpi_size bytes) {
    if (!bytes || bytes > SIZE_MAX - sizeof(Allocation)) {
        fail();
        return nullptr;
    }
    const size_t amount = bytes + sizeof(Allocation);
    auto used = __atomic_load_n(&charged, __ATOMIC_RELAXED);
    do {
        if (amount > SIZE_MAX - used) {
            fail();
            return nullptr;
        }
    } while (!__atomic_compare_exchange_n(&charged, &used, used + amount, false, __ATOMIC_ACQ_REL,
                                          __ATOMIC_RELAXED));
    auto* allocation = static_cast<Allocation*>(kernel::memory::allocate(amount));
    if (!allocation) {
        __atomic_sub_fetch(&charged, amount, __ATOMIC_RELEASE);
        fail();
        return nullptr;
    }
    allocation->bytes = amount;
    auto high = __atomic_load_n(&peak, __ATOMIC_RELAXED);
    while (high < used + amount &&
           !__atomic_compare_exchange_n(&peak, &high, used + amount, false, __ATOMIC_RELAXED,
                                        __ATOMIC_RELAXED)) {
    }
    return allocation + 1;
}

void uacpi_kernel_free(void* pointer) {
    if (pointer) {
        auto* allocation = static_cast<Allocation*>(pointer) - 1;
        __atomic_sub_fetch(&charged, allocation->bytes, __ATOMIC_RELEASE);
        if (!kernel::memory::deallocate(allocation)) {
            kernel::debug::panic("aml", "invalid interpreter allocation");
        }
    }
}

uacpi_status uacpi_kernel_get_rsdp(uacpi_phys_addr* out) {
    const auto view = kernel::memory::boot_information().acpi_rsdp();
    if (!view.data) {
        return UACPI_STATUS_NOT_FOUND;
    }
    *out = reinterpret_cast<uintptr_t>(view.data) - kernel::memory::direct_base;
    return UACPI_STATUS_OK;
}

void* uacpi_kernel_map(uacpi_phys_addr address, uacpi_size bytes) {
    MapGuard guard;
    const bool facs = TUNIX_ACPI_RUNTIME && address == acpi::platform().facs_address;
    const size_t offset = address & 4095;
    if (!bytes || bytes > UINT64_MAX - address || bytes > SIZE_MAX - offset - 4095 - sizeof(Map)) {
        fail();
        return UACPI_MAP_FAILED;
    }

    // Store snapshot bytes and their lifetime record in one charged allocation.
    // FACS instead needs a live shared mapping for the firmware global lock.
    auto* storage = uacpi_kernel_alloc(sizeof(Map) + (facs ? 0 : 4095 + offset + bytes));
    if (!storage)
        return UACPI_MAP_FAILED;
    auto* map = new (storage) Map{};
    const auto reject = [&] {
        uacpi_kernel_free(map);
        fail();
        return UACPI_MAP_FAILED;
    };
    if (facs) {
        uint8_t header[8];
        if (address % 64 || !copy(address, header, sizeof(header)) || header[0] != 'F' ||
            header[1] != 'A' || header[2] != 'C' || header[3] != 'S')
            return reject();
        const uint32_t length = uint32_t(header[4]) | uint32_t(header[5]) << 8 |
                                uint32_t(header[6]) << 16 | uint32_t(header[7]) << 24;
        if (length < 64 || bytes > length)
            return reject();
        map->live = memory::map_firmware({address - offset}, (offset + bytes + 4095) / 4096);
        if (!map->live.base)
            return reject();
        map->pointer = static_cast<uint8_t*>(map->live.base) + offset;
        if (!acpi::track_firmware_view(map->pointer, address, bytes)) {
            if (!memory::unmap_device(map->live))
                debug::panic("acpi", "FACS view rollback failed");
            return reject();
        }
    } else {
        const auto aligned = (reinterpret_cast<uintptr_t>(map + 1) + 4095) & ~uintptr_t(4095);
        map->pointer = reinterpret_cast<void*>(aligned + offset);
        if (!copy(address, map->pointer, bytes)) {
            KLOG(error, "aml", "firmware map rejected address=%x bytes=%u", address,
                 uint64_t(bytes));
            return reject();
        }
    }
    map->bytes = bytes;
    map->next = maps;
    maps = map;
    return map->pointer;
}

void uacpi_kernel_unmap(void* pointer, uacpi_size bytes) {
    MapGuard guard;
    for (Map** link = &maps; *link; link = &(*link)->next) {
        auto* map = *link;
        if (map->pointer != pointer || map->bytes != bytes)
            continue;
        if (map->live.base) {
            acpi::untrack_firmware_view(pointer, bytes);
            if (!memory::unmap_device(map->live))
                debug::panic("aml", "live firmware mapping retirement failed");
        }
        *link = map->next;
        uacpi_kernel_free(map);
        return;
    }
    kernel::debug::panic("aml", "unmatched firmware snapshot release");
}

void uacpi_kernel_log(uacpi_log_level level, const char* message) {
    if (level == UACPI_LOG_ERROR && !__atomic_load_n(&live, __ATOMIC_ACQUIRE)) {
        fail(); // Table-load failures must not publish a partial namespace.
    }
    if (level == UACPI_LOG_ERROR || level == UACPI_LOG_WARN || TUNIX_LOG_LEVEL >= 3) {
        if (kernel::x86::current_cpu().interrupt_depth) {
            using Level = kernel::debug::Level;
            const auto severity = level == UACPI_LOG_ERROR  ? Level::error
                                  : level == UACPI_LOG_WARN ? Level::warning
                                                            : Level::debug;
            kernel::debug::log_from_interrupt(severity, "acpi-aml", "%s", message);
        } else {
            kernel::console::printf("acpi-aml: %s", message);
        }
    }
}

uacpi_u64 uacpi_kernel_get_nanoseconds_since_boot() {
    return kernel::clock::reference_now();
}

void uacpi_kernel_stall(uacpi_u8 microseconds) {
    kernel::clock::delay(uint64_t(microseconds) * 1000);
}

void uacpi_kernel_sleep(uacpi_u64 milliseconds) {
    // A discovery query must not stall boot indefinitely outside AML While loops.
    if (!TUNIX_ACPI_RUNTIME && milliseconds > 1000) {
        fail();
        return;
    }
    if (milliseconds && !kernel::thread::sleep_until(deadline(milliseconds))) {
        fail();
    }
}

uacpi_thread_id uacpi_kernel_get_thread_id() {
    return kernel::thread::current();
}

uacpi_interrupt_state uacpi_kernel_disable_interrupts() {
    return kernel::x86::irq_save().flags;
}

void uacpi_kernel_restore_interrupts(uacpi_interrupt_state flags) {
    kernel::x86::irq_restore({flags});
}

uacpi_handle uacpi_kernel_create_semaphore(uacpi_u32 units) {
    auto* memory = uacpi_kernel_alloc(sizeof(Semaphore));
    return memory ? new (memory) Semaphore{units, {}} : nullptr;
}

void uacpi_kernel_free_semaphore(uacpi_handle handle) {
    static_cast<Semaphore*>(handle)->~Semaphore();
    uacpi_kernel_free(handle);
}

uacpi_status uacpi_kernel_wait_for_semaphore(uacpi_handle handle, uacpi_u16 timeout) {
    auto& semaphore = *static_cast<Semaphore*>(handle);
    if (!timeout) {
        return Semaphore::take(handle) ? UACPI_STATUS_OK : UACPI_STATUS_TIMEOUT;
    }
    // Discovery-only has no event producers; bound its otherwise infinite
    // waits. The persistent runtime honors uACPI semaphore timeout semantics.
    const auto limit = timeout == 0xffff && TUNIX_ACPI_RUNTIME
                           ? UINT64_MAX
                           : deadline(timeout == 0xffff ? 1000 : timeout);
    const auto result = semaphore.waiters.wait(Semaphore::take, handle, limit);
    if (result == kernel::thread::WaitResult::ready) {
        return UACPI_STATUS_OK;
    }
    if (!TUNIX_ACPI_RUNTIME) {
        fail();
    }
    return result == kernel::thread::WaitResult::timed_out ? UACPI_STATUS_TIMEOUT
                                                           : UACPI_STATUS_INTERNAL_ERROR;
}

void uacpi_kernel_signal_semaphore(uacpi_handle handle) {
    auto& semaphore = *static_cast<Semaphore*>(handle);
    if (__atomic_fetch_add(&semaphore.units, 1u, __ATOMIC_RELEASE) == UINT32_MAX) {
        kernel::debug::panic("aml", "semaphore overflow");
    }
    semaphore.waiters.wake_one();
}

uacpi_handle uacpi_kernel_create_spinlock() {
    void* memory = uacpi_kernel_alloc(sizeof(kernel::SpinLock));
    return memory ? new (memory) kernel::SpinLock : nullptr;
}

void uacpi_kernel_free_spinlock(uacpi_handle handle) {
    static_cast<kernel::SpinLock*>(handle)->~SpinLock();
    uacpi_kernel_free(handle);
}

uacpi_cpu_flags uacpi_kernel_lock_spinlock(uacpi_handle handle) {
    const auto saved = kernel::x86::irq_save();
    static_cast<kernel::SpinLock*>(handle)->lock();
    return saved.flags;
}

void uacpi_kernel_unlock_spinlock(uacpi_handle handle, uacpi_cpu_flags flags) {
    static_cast<kernel::SpinLock*>(handle)->unlock();
    kernel::x86::irq_restore({flags});
}
}

namespace kernel::acpi {
void reject_hardware_access() {
    fail();
}

bool runtime_ready() {
    return __atomic_load_n(&live, __ATOMIC_ACQUIRE);
}

bool begin_evaluation() {
    if (!runtime_ready() || !thread::current())
        return false;
    LockedIrq guard(evaluation_lock);
    if (admission_closed)
        return false;
    ++evaluations;
    return true;
}

void end_evaluation() {
    LockedIrq guard(evaluation_lock);
    --evaluations;
}

bool evaluate_integer(const char* path, uint64_t& value) {
    if (!path || !begin_evaluation())
        return false;
    const bool ok = uacpi_eval_simple_integer(nullptr, path, &value) == UACPI_STATUS_OK;
    end_evaluation();
    return ok;
}

bool close_evaluation_admission() {
    LockedIrq guard(evaluation_lock);
    if (evaluations || admission_closed) {
        return false;
    }
    admission_closed = true;
    return true;
}

void open_evaluation_admission() {
    LockedIrq guard(evaluation_lock);
    admission_closed = false;
}

namespace {
struct EvalTest {
    bool ok = true;
};

void eval_test(void* pointer) {
    auto& test = *static_cast<EvalTest*>(pointer);
    for (unsigned i = 0; i < 64; ++i) {
        uint64_t value;
        if (!evaluate_integer("\\_REV", value) || value != 2) {
            test.ok = false;
            break;
        }
        thread::yield();
    }
}
}

bool runtime_self_test() {
    if (!runtime_work_self_test()) {
        return false;
    }
#if TUNIX_ACPI_RUNTIME_TEST
    if (!runtime_memory_self_test()) {
        return false;
    }
#endif
    EvalTest tests[2];
    thread::Thread* threads[2]{};
    bool ok = true;
    for (unsigned i = 0; i < 2; ++i) {
        threads[i] = thread::create(eval_test, &tests[i]);
        if (!threads[i]) {
            ok = false;
        }
    }
    for (unsigned i = 0; i < 2; ++i) {
        if (threads[i]) {
            if (thread::join(*threads[i]) != thread::WaitResult::ready ||
                !thread::reap(*threads[i])) {
                debug::panic("acpi-test", "evaluator retirement failed");
            }
        }
        ok &= tests[i].ok;
    }
    if (ok) {
        KLOG(info, "acpi", "persistent concurrent evaluation passed");
    }
    return ok;
}

const NamespaceRoots& namespace_roots() {
    return result;
}

bool discover_namespace() {
    if (completed) {
        return true;
    }
    auto* worker = thread::create(discover_worker, nullptr, x86::current_cpu().id);
    if (!worker) {
        return false;
    }
    {
        // AML Sleep/Wait may park the worker. The boot continuation otherwise
        // has IF clear, so timer completion needs an explicit interrupt window.
        x86::IrqGuard restore_interrupts;
        x86::enable_interrupts();
        while (!thread::finished(*worker)) {
            if (!thread::run_one()) {
                x86::pause();
            }
        }
    }
    if (!thread::reap(*worker) || !completed) {
        return false;
    }
    for (size_t i = 0; i < result.count; ++i) {
        const auto& root = result.roots[i];
        KLOG(debug, "acpi", "root %s segment=%u buses=%u..%u windows=%u", root.path.data,
             uint64_t(root.segment), uint64_t(root.first_bus), uint64_t(root.last_bus),
             uint64_t(root.window_count));
        for (size_t w = 0; w < root.window_count; ++w) {
            const auto& window = root.windows[w];
            KLOG(debug, "acpi", "window space=%u begin=%x end=%x producer=%u",
                 uint64_t(window.space), window.range.begin, window.range.end,
                 uint64_t(window.producer));
        }
    }
    KLOG(debug, "acpi", "namespace roots copied; interpreter %s; hardware ownership unchanged",
         TUNIX_ACPI_RUNTIME ? "retained" : "released");
    return true;
}
}
#else
namespace kernel::acpi {
namespace {
constinit NamespaceRoots empty_roots{};
}

bool runtime_ready() {
    return false;
}

bool begin_evaluation() {
    return false;
}

void end_evaluation() {}

bool evaluate_integer(const char*, uint64_t&) {
    return false;
}

bool discover_namespace() {
    return false;
}

const NamespaceRoots& namespace_roots() {
    return empty_roots;
}
}
#endif
