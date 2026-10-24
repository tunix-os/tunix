#include <kernel/acpi_namespace.hpp>
#if TUNIX_ACPI_NAMESPACE
#include <kernel/virtual_memory.hpp>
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
// One boot worker exclusively owns the interpreter, allocation budget and maps.
// There are no installed IRQ/Notify handlers and no external interpreter entry.
constexpr size_t heap_limit = 16 * 1024 * 1024;
constexpr size_t mapping_limit = 1024 * 1024;

struct alignas(16) Allocation {
    size_t bytes;
};

struct Map {
    void* allocation;
    void* pointer;
    size_t bytes;
};

Map maps[256];
size_t charged, peak;
bool failed, completed;
acpi::NamespaceRoots result;

uacpi_status deny() {
    failed = true;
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
        failed = true;
        return UACPI_ITERATION_DECISION_BREAK;
    }
    return UACPI_ITERATION_DECISION_CONTINUE;
}

bool integer(uacpi_namespace_node* node, const char* name, uint64_t& value) {
    value = 0;
    const auto status = uacpi_eval_simple_integer(node, name, &value);
    return status == UACPI_STATUS_OK || status == UACPI_STATUS_NOT_FOUND;
}

uacpi_iteration_decision root(void* context, uacpi_namespace_node* node, uacpi_u32) {
    if (result.count == acpi::NamespaceRoots::capacity) {
        failed = true;
        return UACPI_ITERATION_DECISION_BREAK;
    }
    auto& entry = result.roots[result.count];
    entry.status = *static_cast<uint32_t*>(context);
    uint64_t segment, base;
    if (!integer(node, "_SEG", segment) || !integer(node, "_BBN", base) || segment > UINT16_MAX ||
        base > UINT8_MAX) {
        failed = true;
        return UACPI_ITERATION_DECISION_BREAK;
    }
    const char* path = uacpi_namespace_node_generate_absolute_path(node);
    if (!path) {
        failed = true;
        return UACPI_ITERATION_DECISION_BREAK;
    }
    size_t i = 0;
    for (; i + 1 < sizeof(entry.path) && path[i]; ++i) {
        entry.path[i] = path[i];
    }
    const bool fits = !path[i];
    entry.path[i] = 0;
    uacpi_free_absolute_path(path);
    if (!fits ||
        uacpi_for_each_device_resource(node, "_CRS", resource, &entry) != UACPI_STATUS_OK ||
        failed) {
        failed = true;
        return UACPI_ITERATION_DECISION_BREAK;
    }
    if (!acpi::finish_root(entry, segment, base, result)) {
        failed = true;
        return UACPI_ITERATION_DECISION_BREAK;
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
    if (!valid || failed) {
        failed = true;
        return UACPI_ITERATION_DECISION_BREAK;
    }
    if (!matches) {
        return UACPI_ITERATION_DECISION_CONTINUE;
    }
    uint32_t flags;
    if (uacpi_eval_sta(node, &flags) != UACPI_STATUS_OK || failed) {
        failed = true;
        return UACPI_ITERATION_DECISION_BREAK;
    }
    // Discovery records functioning/present roots only. Enabled/ownership bits
    // are not inferred; this snapshot is not assignment eligibility evidence.
    if (!(flags & (1u | 8u))) {
        return UACPI_ITERATION_DECISION_NEXT_PEER;
    }
    return root(&flags, node, depth);
}

void discover(void*) {
    auto status =
        uacpi_initialize(UACPI_FLAG_NO_ACPI_MODE | UACPI_FLAG_BAD_CSUM_FATAL |
                         UACPI_FLAG_BAD_TBL_SIGNATURE_FATAL | UACPI_FLAG_PROACTIVE_TBL_CSUM);
    if (status == UACPI_STATUS_OK && !failed) {
        status = uacpi_namespace_load();
    }
    if (status == UACPI_STATUS_OK && !failed) {
        status =
            uacpi_namespace_for_each_child(uacpi_namespace_root(), visit, nullptr,
                                           UACPI_OBJECT_DEVICE_BIT, UACPI_MAX_DEPTH_ANY, nullptr);
    }
    const bool ok = status == UACPI_STATUS_OK && !failed && result.count;
    KLOG(debug, "aml", "namespace query status=%s accepted=%u roots=%u peak-bytes=%u",
         uacpi_status_to_string(status), uint64_t(ok), uint64_t(result.count), uint64_t(peak));
    // No namespace pointers escape. Reset also proves that table/temporary map
    // ownership is independent of the copied result.
    uacpi_state_reset();
    size_t retained_maps = 0;
    for (const auto& map : maps) {
        if (map.pointer) {
            ++retained_maps;
            failed = true;
        }
    }
    KLOG(debug, "aml", "interpreter cleanup bytes=%u mappings=%u", uint64_t(charged),
         uint64_t(retained_maps));
    if (charged) {
        failed = true;
    }
    completed = ok && !failed;
    if (!completed) {
        result = {};
    }
}
}

// The vendored default_handlers.c is deliberately excluded from this profile.
// This is the sole pinned internal integration point; no upstream files change.
// Reject OpRegion access before it can map/read device memory (reads can have
// side effects too). Table mappings remain independent immutable snapshots.
namespace {
uacpi_status query_region(uacpi_region_op operation, void* data) {
    if (operation == UACPI_REGION_OP_ATTACH) {
        static_cast<uacpi_region_attach_data*>(data)->out_region_context = nullptr;
        return UACPI_STATUS_OK;
    }
    if (operation == UACPI_REGION_OP_DETACH) {
        return UACPI_STATUS_OK;
    }
    KLOG(error, "aml", "operation region access denied by discovery profile");
    return deny();
}
}

extern "C" {
void uacpi_install_default_address_space_handlers() {
    constexpr uacpi_address_space spaces[] = {
        UACPI_ADDRESS_SPACE_SYSTEM_MEMORY, UACPI_ADDRESS_SPACE_SYSTEM_IO,
        UACPI_ADDRESS_SPACE_PCI_CONFIG, UACPI_ADDRESS_SPACE_TABLE_DATA};
    for (const auto space : spaces) {
        if (uacpi_install_address_space_handler(uacpi_namespace_root(), space, query_region,
                                                nullptr) != UACPI_STATUS_OK) {
            failed = true;
        }
    }
}

void* uacpi_kernel_alloc(uacpi_size bytes) {
    if (!bytes || bytes > heap_limit - charged ||
        sizeof(Allocation) > heap_limit - charged - bytes) {
        failed = true;
        return nullptr;
    }
    auto* allocation =
        static_cast<Allocation*>(kernel::memory::allocate(bytes + sizeof(Allocation)));
    if (!allocation) {
        failed = true;
        return nullptr;
    }
    allocation->bytes = bytes + sizeof(Allocation);
    charged += allocation->bytes;
    if (charged > peak) {
        peak = charged;
    }
    return allocation + 1;
}

void uacpi_kernel_free(void* pointer) {
    if (pointer) {
        auto* allocation = static_cast<Allocation*>(pointer) - 1;
        charged -= allocation->bytes;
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
    if (!bytes || bytes > mapping_limit || bytes > UINT64_MAX - address) {
        failed = true;
        return UACPI_MAP_FAILED;
    }
    for (auto& map : maps) {
        if (map.pointer) {
            continue;
        }
        void* allocation = uacpi_kernel_alloc(bytes + 8192);
        if (!allocation) {
            return UACPI_MAP_FAILED;
        }
        // Preserve physical page offset while supplying a private table snapshot.
        const auto aligned = (reinterpret_cast<uintptr_t>(allocation) + 4095) & ~uintptr_t(4095);
        auto* pointer = reinterpret_cast<void*>(aligned + (address & 4095));
        if (!copy(address, pointer, bytes)) {
            KLOG(error, "aml", "firmware map rejected address=%x bytes=%u", address,
                 uint64_t(bytes));
            uacpi_kernel_free(allocation);
            failed = true;
            return UACPI_MAP_FAILED;
        }
        map = {allocation, pointer, bytes};
        return pointer;
    }
    failed = true;
    return UACPI_MAP_FAILED;
}

void uacpi_kernel_unmap(void* pointer, uacpi_size bytes) {
    for (auto& map : maps) {
        if (map.pointer == pointer && map.bytes == bytes) {
            uacpi_kernel_free(map.allocation);
            map = {};
            return;
        }
    }
    kernel::debug::panic("aml", "unmatched firmware snapshot release");
}

void uacpi_kernel_log(uacpi_log_level level, const char* message) {
    if (level == UACPI_LOG_ERROR) {
        failed = true; // Table-load failures must not publish a partial namespace.
    }
    if (level == UACPI_LOG_ERROR || level == UACPI_LOG_WARN || TUNIX_LOG_LEVEL >= 3) {
        kernel::console::printf("acpi-aml: %s", message);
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
    if (milliseconds > 1000) {
        failed = true;
        return;
    }
    if (milliseconds && !kernel::thread::sleep_until(deadline(milliseconds))) {
        failed = true;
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
    // There is one interpreter worker: an unbounded firmware Event wait cannot
    // gain a signal from an ACPI interrupt in this profile. Bound it explicitly.
    const auto limit = deadline(timeout == 0xffff ? 1000 : timeout);
    const auto result = semaphore.waiters.wait(Semaphore::take, handle, limit);
    if (result == kernel::thread::WaitResult::ready) {
        return UACPI_STATUS_OK;
    }
    failed = true;
    return UACPI_STATUS_TIMEOUT;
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

uacpi_status uacpi_kernel_pci_device_open(uacpi_pci_address, uacpi_handle*) {
    return deny();
}

void uacpi_kernel_pci_device_close(uacpi_handle) {}

uacpi_status uacpi_kernel_io_map(uacpi_io_addr, uacpi_size, uacpi_handle*) {
    return deny();
}

void uacpi_kernel_io_unmap(uacpi_handle) {}

#define DENIED_IO(bits)                                                                            \
    uacpi_status uacpi_kernel_pci_read##bits(uacpi_handle, uacpi_size, uacpi_u##bits*) {           \
        return deny();                                                                             \
    }                                                                                              \
    uacpi_status uacpi_kernel_pci_write##bits(uacpi_handle, uacpi_size, uacpi_u##bits) {           \
        return deny();                                                                             \
    }                                                                                              \
    uacpi_status uacpi_kernel_io_read##bits(uacpi_handle, uacpi_size, uacpi_u##bits*) {            \
        return deny();                                                                             \
    }                                                                                              \
    uacpi_status uacpi_kernel_io_write##bits(uacpi_handle, uacpi_size, uacpi_u##bits) {            \
        return deny();                                                                             \
    }
DENIED_IO(8)
DENIED_IO(16)
DENIED_IO(32)
#undef DENIED_IO
#define DENIED_MMIO(bits)                                                                          \
    uacpi_u##bits uacpi_kernel_mmio_read##bits(void*) {                                            \
        failed = true;                                                                             \
        return 0;                                                                                  \
    }                                                                                              \
    void uacpi_kernel_mmio_write##bits(void*, uacpi_u##bits) {                                     \
        failed = true;                                                                             \
    }
DENIED_MMIO(8)
DENIED_MMIO(16)
DENIED_MMIO(32)
DENIED_MMIO(64)
#undef DENIED_MMIO

uacpi_status uacpi_kernel_handle_firmware_request(uacpi_firmware_request*) {
    return deny();
}

uacpi_status uacpi_kernel_install_interrupt_handler(uacpi_u32, uacpi_interrupt_handler,
                                                    uacpi_handle, uacpi_handle*) {
    return deny();
}

uacpi_status uacpi_kernel_uninstall_interrupt_handler(uacpi_interrupt_handler, uacpi_handle) {
    return deny();
}

// No Notify handlers are installed; work creation must fail rather than lose a
// scheduled callback or leak its enrollment. SCI/GPE is compiled out.
uacpi_handle uacpi_kernel_create_work_item() {
    failed = true;
    return nullptr;
}

void uacpi_kernel_free_work_item(uacpi_handle) {
    kernel::debug::panic("aml", "unexpected work item");
}

void uacpi_kernel_schedule_work(uacpi_work_type, uacpi_handle, uacpi_work_handler, uacpi_handle) {
    kernel::debug::panic("aml", "unexpected asynchronous work");
}

uacpi_status uacpi_kernel_wait_for_work_completion() {
    return UACPI_STATUS_OK;
}
}

namespace kernel::acpi {
const NamespaceRoots& namespace_roots() {
    return result;
}

bool discover_namespace() {
    if (completed) {
        return true;
    }
    auto* worker = thread::create(discover, nullptr, x86::current_cpu().id);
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
        KLOG(debug, "acpi", "root %s segment=%u buses=%u..%u windows=%u", root.path,
             uint64_t(root.segment), uint64_t(root.first_bus), uint64_t(root.last_bus),
             uint64_t(root.window_count));
        for (size_t w = 0; w < root.window_count; ++w) {
            const auto& window = root.windows[w];
            KLOG(debug, "acpi", "window space=%u begin=%x end=%x producer=%u",
                 uint64_t(window.space), window.range.begin, window.range.end,
                 uint64_t(window.producer));
        }
    }
    KLOG(debug, "acpi",
         "namespace roots copied; interpreter released; hardware ownership unchanged");
    return true;
}
}
#else
namespace kernel::acpi {
bool discover_namespace() {
    return false;
}

const NamespaceRoots& namespace_roots() {
    static NamespaceRoots empty;
    return empty;
}
}
#endif
