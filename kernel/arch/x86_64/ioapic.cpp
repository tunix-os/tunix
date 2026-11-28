#include <kernel/irq.hpp>
#include <kernel/apic.hpp>
#include <kernel/clock.hpp>
#include <kernel/virtual_memory.hpp>
#include <kernel/spinlock.hpp>
#include <kernel/x86_io.hpp>
#include <kernel/debug.hpp>
#include <kernel/smp.hpp>
#include <kernel/wait.hpp>

namespace kernel::irq {
namespace {
struct Controller {
    volatile uint32_t* registers;
    uint32_t base, count;
};

Controller* controllers;
size_t controller_count;

// The I/O APIC uses a selector/data register window. Serialize the pair so
// one CPU cannot redirect another's register access between the two writes.
SpinLock window_lock;
Route* routes;
size_t route_capacity;
size_t route_count;
Remap remap;
void* remap_context;
bool remap_sleepable;
thread::Mutex control_mutex;

// Routing changes belong to the BSP control plane and may perform RPCs.
// Hard IRQs, deferred callbacks, and caller-held atomic exclusions are rejected.
bool control_context() {
    const auto& cpu = x86::current_cpu();
    return !cpu.id.value && !cpu.interrupt_depth && !cpu.draining_work && !preempt::depth();
}

// Boot and immutable-format operations retain their original IF-preserving
// exclusion. Mutable remappers serialize in sleepable, BSP-pinned context.
class Control {
public:
    Control() : saved_(x86::irq_save()) {
        valid_ = control_context();
        if (!remap_sleepable) {
            return;
        }
        x86::irq_restore(saved_);
        restored_ = true;
        valid_ = valid_ && preempt::can_block() && thread::affinity(*thread::current()) == 1;
        if (valid_) {
            valid_ = locked_ = control_mutex.lock();
        }
    }

    ~Control() {
        if (locked_) {
            control_mutex.unlock();
        }
        if (!restored_) {
            x86::irq_restore(saved_);
        }
    }

    explicit operator bool() const {
        return valid_;
    }

private:
    x86::IrqState saved_;
    bool valid_ = false, locked_ = false, restored_ = false;
};

struct Changing {
    explicit Changing(Route& r) : route(r) {
        route.changing = true;
    }

    ~Changing() {
        route.changing = false;
    }

    Route& route;
};

uint32_t read(Controller& c, uint32_t reg) {
    c.registers[0] = reg;
    return c.registers[4];
}

void write(Controller& c, uint32_t reg, uint32_t value) {
    c.registers[0] = reg;
    c.registers[4] = value;
}

Controller* controller(acpi::Gsi gsi) {
    for (size_t i = 0; i < controller_count; ++i)
        if (gsi.value >= controllers[i].base &&
            gsi.value - controllers[i].base < controllers[i].count)
            return &controllers[i];
    return nullptr;
}

void entry(x86::InterruptFrame& frame) {
    auto* route = static_cast<Route*>(x86::current_cpu().irq_routes[frame.vector]);
    if (!route || !route->handler || route->cpu.value != x86::current_cpu().id.value ||
        route->vector != frame.vector)
        return;
    __atomic_add_fetch(&route->deliveries, uint64_t(1), __ATOMIC_RELAXED);
    route->handler(route->context);
}

// Mask the old entry before changing destination/vector. A level source
// with remote IRR set is still in service and cannot be safely retargeted.
bool program(Route& route, uint32_t destination, bool enabled) {
    auto* c = controller(route.gsi);
    if (!c || (!remap && destination > 255))
        return false; // Compatibility-format redirection has an eight-bit destination.
    route.prepared = false;
    const auto reg = 0x10 + 2 * (route.gsi.value - c->base);
    if (remap) {
        // A mutable IRTE takes effect before the redirection entry is committed.
        // Recheck quiescence before publishing the replacement destination.
        LockedIrq guard(window_lock);
        const auto old = read(*c, reg);
        if ((old & ((1u << 16) | (1u << 14))) != (1u << 16))
            return false;
    }
    PreparedRoute prepared;
    if (remap && !remap(remap_context, c - controllers, route.gsi.value - c->base, destination, route.vector,
                        route.level, prepared)) {
        return false;
    }
    LockedIrq guard(window_lock);
    const auto old = read(*c, reg);
    write(*c, reg, old | (1u << 16));
    if (old & (1u << 14))
        return false; // Level delivery still outstanding.
    write(*c, reg + 1, remap ? prepared.entry >> 32 : destination << 24);
    const uint32_t value = (remap ? uint32_t(prepared.entry) : route.vector) |
                           (route.level ? 1u << 15 : 0) | (route.low ? 1u << 13 : 0) |
                           (enabled ? 0 : 1u << 16);
    write(*c, reg, value);
    (void)read(*c, reg);
    route.enabled = enabled;
    route.directed_eoi = prepared.directed_eoi;
    route.eoi_vector = prepared.eoi_vector;
    route.prepared = true;
    return true;
}

} // namespace

void finish_eoi(uint8_t vector) {
    const auto& cpu = x86::current_cpu();
    if (cpu.handlers[vector] != entry) {
        return; // Message vectors have a different object layout.
    }
    auto* route = static_cast<Route*>(cpu.irq_routes[vector]);
    if (route && route->level && route->directed_eoi) {
        auto* c = controller(route->gsi);
        c->registers[0x40 / 4] = route->eoi_vector;
    }
}

bool remapping_quiescent() {
    x86::IrqGuard guard;
    if (!control_context() || remap || !controller_count) {
        return false;
    }
    for (size_t i = 0; i < route_count; ++i) {
        if (routes[i].handler || routes[i].enabled) {
            return false;
        }
    }
    for (size_t i = 0; i < acpi::platform().nmi_count; ++i) {
        if (!acpi::platform().nmis[i].local) {
            return false;
        }
    }
    LockedIrq lock(window_lock);
    for (size_t i = 0; i < controller_count; ++i) {
        auto& c = controllers[i];
        for (unsigned pin = 0; pin < c.count; ++pin)
            if ((read(c, 0x10 + pin * 2) & ((1 << 16) | (1 << 14))) != (1 << 16))
                return false;
    }
    return true;
}

bool valid_gsi(acpi::Gsi gsi) {
    return controller(gsi) != nullptr;
}

unsigned controller_pins(size_t index) {
    return index < controller_count ? controllers[index].count : 0;
}

bool install_remapper(Remap formatter, void* context, bool directed_eoi) {
    x86::IrqGuard guard;
    if (!formatter || !remapping_quiescent()) {
        return false;
    }
    if (directed_eoi) {
        // AMD's table index differs from the delivered vector. Directed EOI
        // avoids clearing another pin whose index matches that vector.
        for (size_t i = 0; i < controller_count; ++i)
            if ((read(controllers[i], 1) & 255) < 0x20)
                return false;
        for (unsigned i = 0; i < smp::online_count(); ++i) {
            bool supported = false;
            if (!smp::call(
                    {i}, [](void* p) { *static_cast<bool*>(p) = apic::read(0x30) & (1u << 24); },
                    &supported) ||
                !supported) {
                return false;
            }
        }
        for (unsigned i = 0; i < smp::online_count(); ++i) {
            if (!smp::call(
                    {i}, [](void*) { apic::write(0xf0, apic::read(0xf0) | (1u << 12)); },
                    nullptr)) {
                debug::panic("irq", "directed EOI transition incomplete");
            }
        }
    }
    remap_context = context;
    remap = formatter;
    remap_sleepable = true;
    return true;
}

namespace {
void message_entry(x86::InterruptFrame& frame) {
    auto* message = static_cast<Message*>(x86::current_cpu().irq_routes[frame.vector]);
    if (message && message->handler) {
        message->handler(message->context);
    }
}
}

namespace {
bool create_message_local(Message& message, Handler handler, void* context) {
    auto& cpu = x86::current_cpu(); // IF clear, local call or bounded SMP RPC.
    if (message.vector) {
        if (message.cpu.value != cpu.id.value || message.handler ||
            cpu.irq_routes[message.vector] || apic::pending(message.vector))
            return false;
        message.handler = handler;
        message.context = context;
        cpu.irq_routes[message.vector] = &message;
        return true;
    }
    for (unsigned vector = 0x30; vector < 0xe0; ++vector) {
        if (!cpu.vector_used[vector] && !cpu.handlers[vector]) {
            message = {handler, context, static_cast<uint8_t>(vector), cpu.id};
            cpu.vector_used[vector] = true;
            cpu.irq_routes[vector] = &message;
            cpu.handlers[vector] = message_entry;
            return true;
        }
    }
    return false;
}

bool retire_message_local(Message& message) {
    auto& cpu = x86::current_cpu();
    if (cpu.id.value != message.cpu.value || !message.vector ||
        cpu.irq_routes[message.vector] != &message || apic::pending(message.vector))
        return false;
    cpu.irq_routes[message.vector] = nullptr;
    message.handler = nullptr;
    message.context = nullptr;
    return true; // Vector remains a reserved EOI-only tombstone on this CPU.
}

bool remote_message_context(x86::CpuId target) {
    return control_context() && target.value < smp::online_count() && preempt::can_block() &&
           thread::current() && thread::affinity(*thread::current()) == 1;
}
}

bool create_message(Message& message, Handler handler, void* context, x86::CpuId target) {
    if (!handler)
        return false;
    if (!target.value) {
        x86::IrqGuard guard;
        return control_context() && create_message_local(message, handler, context);
    }
    if (!remote_message_context(target))
        return false;

    struct Work {
        Message& message;
        Handler handler;
        void* context;
        bool okay = false;
    } work{message, handler, context};

    return smp::call(
               target,
               [](void* p) {
                   auto& w = *static_cast<Work*>(p);
                   w.okay = create_message_local(w.message, w.handler, w.context);
               },
               &work) &&
           work.okay;
}

bool retire_message(Message& message) {
    if (!message.cpu.value) {
        x86::IrqGuard guard;
        return control_context() && retire_message_local(message);
    }
    if (!remote_message_context(message.cpu))
        return false;

    struct Work {
        Message& message;
        bool okay = false;
    } work{message};

    return smp::call(
               message.cpu,
               [](void* p) {
                   auto& w = *static_cast<Work*>(p);
                   w.okay = retire_message_local(w.message);
               },
               &work) &&
           work.okay;
}

bool initialize() {
    const auto& platform = acpi::platform();
    if (controllers || !platform.io_apic_count)
        return false;
    controllers = static_cast<Controller*>(memory::allocate_zeroed(platform.io_apic_count,
                                                                   sizeof(Controller)));
    if (!controllers)
        return false;
    for (size_t i = 0; i < platform.io_apic_count; ++i) {
        const auto& source = platform.io_apics[i];
        const auto mapping = memory::map_device({source.address}, 1);
        if (!mapping.base) {
            apic::report_mapping_failure("I/O APIC", source.address);
            return false;
        }
        auto& c = controllers[controller_count];
        c.registers = static_cast<volatile uint32_t*>(mapping.base);
        c.base = source.base.value;
        const auto version = read(c, 1);
        c.count = ((version >> 16) & 255) + 1;
        if (c.count > 120 || c.base > UINT32_MAX - c.count) {
            KLOG(error, "irq", "invalid I/O APIC geometry address=%x gsi=%u version-register=%x",
                 source.address, uint64_t(c.base), uint64_t(version));
            return false;
        }
        for (size_t j = 0; j < controller_count; ++j)
            if (c.base < controllers[j].base + controllers[j].count &&
                controllers[j].base < c.base + c.count) {
                KLOG(error, "irq", "overlapping I/O APIC ranges gsi=%u pins=%u peer-gsi=%u peer-pins=%u",
                     uint64_t(c.base), uint64_t(c.count), uint64_t(controllers[j].base),
                     uint64_t(controllers[j].count));
                return false;
            }
        KLOG(debug, "irq", "I/O APIC address=%x GSI base=%u pins=%u firmware ID=%u",
             source.address, uint64_t(c.base), uint64_t(c.count), uint64_t(source.id));
        for (uint32_t pin = 0; pin < c.count; ++pin)
            write(c, 0x10 + pin * 2, 1u << 16);
        route_capacity += c.count;
        ++controller_count;
    }
    // Global NMI sources are reserved; ordinary route allocation excludes them.
    for (size_t i = 0; i < platform.nmi_count; ++i) {
        const auto& n = platform.nmis[i];
        if (n.local)
            continue;
        auto* c = controller(n.gsi);
        if (!c || x86::current_cpu().apic_id.value > 255)
            return false;
        const auto reg = 0x10 + 2 * (n.gsi.value - c->base);
        write(*c, reg + 1, x86::current_cpu().apic_id.value << 24);
        write(*c, reg,
              0x400 | ((n.flags & 3) == 3 ? 1u << 13 : 0) |
                  (((n.flags >> 2) & 3) == 3 ? 1u << 15 : 0));
    }
    // A GSI has one stable Route, including while its vector is being moved.
    routes = static_cast<Route*>(memory::allocate_zeroed(route_capacity, sizeof(Route)));
    return routes != nullptr;
}

// Published I/O APIC routes and their EOI tombstones have boot lifetime.
// The target CPU's architectural vector table already records every reservation.
static uint8_t reserved_vector(const x86::CpuLocal& cpu, const Route& route) {
    for (unsigned vector = 0x30; vector < 0xe0; ++vector)
        if (cpu.handlers[vector] == entry && cpu.irq_routes[vector] == &route)
            return vector;
    return 0;
}

Route* create(acpi::Gsi gsi, bool level, bool low, Handler handler, void* context) {
    Control guard;
    if (!guard)
        return nullptr;
    auto& cpu = x86::current_cpu();
    if (cpu.id.value || !handler || !controller(gsi) ||
        (!remap && cpu.apic_id.value > 255))
        return nullptr;
    for (size_t i = 0; i < route_count; ++i)
        if (routes[i].gsi.value == gsi.value) {
            auto& route = routes[i];
            const auto reserved = reserved_vector(cpu, route);
            if (route.handler || route.enabled || !reserved)
                return nullptr;
            Changing transaction(route);
            route.cpu = {0};
            route.vector = reserved;
            route.level = level;
            route.low = low;
            route.handler = handler;
            route.context = context;
            if (!program(route, cpu.apic_id.value, false)) {
                route.handler = nullptr;
                route.context = nullptr;
                return nullptr;
            }
            cpu.irq_routes[route.vector] = &route;
            return &route;
        }
    for (size_t i = 0; i < acpi::platform().nmi_count; ++i)
        if (!acpi::platform().nmis[i].local && acpi::platform().nmis[i].gsi.value == gsi.value)
            return nullptr;
    unsigned vector;
    for (vector = 0x30; vector < 0xe0; ++vector)
        if (!cpu.vector_used[vector] && !cpu.handlers[vector])
            break;
    if (vector == 0xe0 || route_count == route_capacity)
        return nullptr;
    auto& route = routes[route_count];
    route = {gsi, cpu.id, uint8_t(vector), level, low, false, handler, context, 0};
    // Reserve before sleepable preparation: another BSP thread may allocate
    // an MSI vector while this thread waits for the IOMMU completion.
    cpu.vector_used[vector] = true;
    cpu.irq_routes[vector] = &route;
    cpu.handlers[vector] = entry;
    ++route_count;
    if (!program(route, cpu.apic_id.value, false)) {
        route.handler = nullptr;
        route.context = nullptr;
        return nullptr; // Stable masked tombstone; no vector or route reuse race.
    }
    return &route;
}

bool mask(Route& route) {
    x86::IrqGuard exclusion;
    if (!control_context())
        return false;
    auto* c = controller(route.gsi);
    if (!c)
        return false;
    LockedIrq guard(window_lock);
    const auto reg = 0x10 + 2 * (route.gsi.value - c->base);
    write(*c, reg, read(*c, reg) | (1u << 16));
    (void)read(*c, reg);
    route.enabled = false;
    return true;
}

bool mask_from_interrupt(Route& route) {
    if (!x86::current_cpu().interrupt_depth || x86::interrupts_enabled() ||
        route.cpu.value != x86::current_cpu().id.value)
        return false;
    auto* c = controller(route.gsi);
    if (!c)
        return false;
    LockedIrq guard(window_lock);
    const auto reg = 0x10 + 2 * (route.gsi.value - c->base);
    write(*c, reg, read(*c, reg) | (1u << 16));
    (void)read(*c, reg);
    route.enabled = false;
    return true;
}

bool unmask(Route& route) {
    x86::IrqGuard exclusion;
    if (!control_context())
        return false;
    // Migration supplies the destination through the controller high word.
    auto* c = controller(route.gsi);
    if (!c || !route.handler || route.changing || !route.prepared)
        return false;
    LockedIrq guard(window_lock);
    asm volatile("mfence" : : : "memory");
    const auto reg = 0x10 + 2 * (route.gsi.value - c->base);
    write(*c, reg, read(*c, reg) & ~(1u << 16));
    (void)read(*c, reg);
    route.enabled = true;
    return true;
}

// Keep the source masked while draining the old target and installing the
// new target. Reserved old vectors absorb late deliveries without a stale handler.
bool migrate(Route& route, x86::CpuId target) {
    Control exclusion;
    if (!exclusion)
        return false;
    if (x86::current_cpu().id.value || target.value >= smp::online_count() ||
        (!remap && x86::cpu_at(target).apic_id.value > 255) || !mask(route))
        return false;
    if (target.value == route.cpu.value)
        return true;
    Changing transaction(route);
    const auto old_cpu = route.cpu;

    struct Change {
        Route* route;
        uint8_t vector;
        bool ok;
    } old{&route, route.vector, false}, next{&route, 0, false};

    // Low-priority mailbox executes after pending device IRQs; leave the old
    // vector reserved as an EOI-only tombstone for any late delivery.
    if (!smp::call(
            route.cpu,
            [](void* p) {
                auto& change = *static_cast<Change*>(p);
                change.ok = !apic::pending(change.vector);
                // Keep a stable EOI-only route for a late old-vector delivery.
            },
            &old) ||
        !old.ok)
        return false;
    if (!smp::call(
            target,
            [](void* p) {
                auto& change = *static_cast<Change*>(p);
                auto& cpu = x86::current_cpu();
                const auto reserved = reserved_vector(cpu, *change.route);
                if (reserved) {
                    if (apic::pending(reserved))
                        return;
                    cpu.irq_routes[reserved] = change.route;
                    change.vector = reserved;
                    change.ok = true;
                    return;
                }
                for (unsigned v = 0x30; v < 0xe0; ++v)
                    if (!cpu.vector_used[v] && !cpu.handlers[v]) {
                        cpu.vector_used[v] = true;
                        cpu.irq_routes[v] = change.route;
                        cpu.handlers[v] = entry;
                        change.vector = v;
                        change.ok = true;
                        break;
                    }
            },
            &next) ||
        !next.ok) {
        smp::call(
            old_cpu,
            [](void* p) {
                auto& c = *static_cast<Change*>(p);
                x86::current_cpu().irq_routes[c.vector] = c.route;
            },
            &old);
        return false;
    }
    route.cpu = target;
    route.vector = next.vector;
    if (program(route, x86::cpu_at(target).apic_id.value, false))
        return true;
    smp::call(
        target,
        [](void* p) {
            auto& c = *static_cast<Change*>(p);
            x86::current_cpu().irq_routes[c.vector] = c.route;
        },
        &next);
    route.cpu = old_cpu;
    route.vector = old.vector;
    smp::call(
        old_cpu,
        [](void* p) {
            auto& c = *static_cast<Change*>(p);
            x86::current_cpu().irq_routes[c.vector] = c.route;
        },
        &old);
    return false; // Original route remains masked; caller can retry safely.
}

// Retirement removes handler ownership only after pending delivery drains.
// The vector reservation survives so late interrupts still receive proper EOI.
bool retire(Route& route) {
    Control exclusion;
    if (!exclusion)
        return false;
    if (x86::current_cpu().id.value || !mask(route))
        return false;
    Changing transaction(route);

    struct Retire {
        Route* route;
        bool ok;
    } request{&route, false};

    return smp::call(
               route.cpu,
               [](void* p) {
                   auto& r = *static_cast<Retire*>(p);
                   r.ok = !apic::pending(r.route->vector);
                   if (r.ok) {
                       // Tombstones retain directed-EOI metadata, never a freed object.
                       r.route->handler = nullptr;
                       r.route->context = nullptr;
                   }
               },
               &request) &&
           request.ok;
}

namespace {
Route* test_route;
volatile uint64_t* test_hpet;
unsigned comparator;
uint64_t configuration;
bool using_pit;
unsigned retriggers;

void test_handler(void*) {
    if (using_pit)
        return; // PIT mode 0 produces one edge per programmed count.
    if (retriggers) {
        --retriggers;
        return;
    } // Deliberately retain level for one EOI.
    test_hpet[(0x100 + comparator * 0x20) / 8] = configuration;
    test_hpet[0x20 / 8] = 1ull << comparator; // Deassert before LAPIC EOI.
}

bool fire() {
    if (using_pit) {
        x86::out8(0x43, 0x30);
        x86::out8(0x40, 0xff);
        x86::out8(0x40, 0x1f);
        return true;
    } else {
        const auto index = (0x100 + comparator * 0x20) / 8;
        auto margin = clock::hpet_frequency() / 200;
        const auto minimum = uint64_t(acpi::platform().hpets[0].minimum_tick) * 2;
        if (margin < minimum)
            margin = minimum;
        for (unsigned attempt = 0; attempt < 3; ++attempt) {
            test_hpet[index] = configuration;
            test_hpet[0x20 / 8] = 1ull << comparator;
            const auto target = test_hpet[0xf0 / 8] + margin;
            test_hpet[index + 1] = target;
            test_hpet[index] = configuration | (1u << 2);
            // A long SMI can pass the comparator while it is disabled. Retry
            // unless an interrupt is already pending or the handler completed.
            const auto current = test_hpet[0xf0 / 8];
            const auto remaining = (target - current) & UINT32_MAX;
            const bool future = configuration & (1u << 8) ? remaining && remaining < (1ull << 31)
                                                          : current < target;
            if (future || (test_hpet[0x20 / 8] & (1ull << comparator)) ||
                !(test_hpet[index] & (1u << 2)))
                return true;
        }
        test_hpet[index] = configuration;
        return false;
    }
}

bool delivery(unsigned expected = 1) {
    x86::IrqGuard restore;
    const auto count = __atomic_load_n(&test_route->deliveries, __ATOMIC_ACQUIRE);
    if (!unmask(*test_route))
        return false;
    if (!fire())
        return false;
    x86::enable_interrupts();
    const auto limit = clock::now() + 200000000;
    while (__atomic_load_n(&test_route->deliveries, __ATOMIC_ACQUIRE) == count &&
           clock::now() < limit)
        x86::pause();
    // Wait through EOI and ensure a level source does not continually retrigger.
    clock::delay(2000000);
    x86::disable_interrupts();
    mask(*test_route);
    return __atomic_load_n(&test_route->deliveries, __ATOMIC_ACQUIRE) == count + expected;
}
}

bool external_self_test() {
    test_hpet = clock::hpet_registers();
    if (test_hpet) {
        const auto last = (test_hpet[0] >> 8) & 31;
        for (comparator = 0; comparator <= last && !test_route; ++comparator) {
            const auto cap = test_hpet[(0x100 + comparator * 0x20) / 8];
            KLOG(debug, "hpet", "comparator=%u capabilities=%x", uint64_t(comparator), cap);
            for (unsigned gsi = 16; gsi < 32; ++gsi) {
                if (!(cap & (1ull << (32 + gsi))))
                    continue;
                test_route = create({gsi}, true, false, test_handler, nullptr);
                if (test_route) {
                    configuration = (uint64_t(gsi) << 9) | 2;
                    if (!(cap & (1u << 5)) || !(test_hpet[0] & (1u << 13)))
                        configuration |= 1u << 8;
                    break;
                }
            }
        }
        if (test_route)
            --comparator;
    }
    if (!test_route) {
        using_pit = true;
        uint32_t gsi = 0;
        uint16_t flags = 0;
        for (size_t i = 0; i < acpi::platform().override_count; ++i)
            if (acpi::platform().overrides[i].source == 0) {
                gsi = acpi::platform().overrides[i].gsi.value;
                flags = acpi::platform().overrides[i].flags;
            }
        // PIT is an ISA edge source; conflicting firmware trigger wiring fails.
        if (((flags >> 2) & 3) == 3)
            return false;
        test_route = create({gsi}, false, (flags & 3) == 3, test_handler, nullptr);
    }
    if (!test_route || !delivery() || !delivery())
        return false;
    if (!using_pit) {
        retriggers = 1;
        if (!delivery(2))
            return false;
    }
    KLOG(info, "irq", "source=%s GSI=%u vector=%x delivery, EOI and rearm passed",
         using_pit ? "PIT" : "HPET-level", uint64_t(test_route->gsi.value),
         uint64_t(test_route->vector));
    return true;
}

bool migration_self_test(x86::CpuId target) {
    return test_route && migrate(*test_route, target) && delivery() && migrate(*test_route, {0}) &&
           delivery() && retire(*test_route);
}

bool finish_self_tests() {
    if (!test_route || !test_route->handler) {
        test_route = nullptr;
        return true;
    }
    if (!using_pit) {
        test_hpet[(0x100 + comparator * 0x20) / 8] = configuration;
        test_hpet[0x20 / 8] = 1ull << comparator;
    }
    if (!retire(*test_route)) {
        return false;
    }
    test_route = nullptr;
    return true;
}
}
