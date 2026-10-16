#include "../proc/user_internal.hpp"
#include <kernel/irq.hpp>
#include <kernel/x86_io.hpp>

namespace kernel::user {
namespace {
// Bootstrap provides one concrete, exclusive device grant. The transport has
// no dependence on PIT logic: future enumerators can supply more such bindings.
struct Binding {
    thread::Mutex control;
    SpinLock lock;
    thread::WaitQueue events;
    irq::Route* route = nullptr;
    int32_t owner = 0;
    uint32_t generation = 0;
    uint64_t sequence = 0, delivered = 0;
    bool pending = false;
};

Binding pit;

class Bsp {
public:
    Bsp() : thread_(*thread::current()), affinity_(thread::affinity(thread_)) {
        if (!thread::set_affinity(thread_, 1))
            debug::panic("user-irq", "BSP affinity failed");
        while (x86::current_cpu().id.value)
            thread::yield();
    }

    ~Bsp() {
        thread::set_affinity(thread_, affinity_);
    }

private:
    thread::Thread& thread_;
    uint64_t affinity_;
};

uint64_t handle() {
    return (uint64_t(pit.generation) << 32) | 1;
}

bool authorized(Process& p) {
    LockedIrq guard(p.authority_lock);
    return p.capabilities & (1ull << TU_DEVICE_PIT);
}

void interrupt(void*) {
    {
        LockedIrq guard(pit.lock);
        // Mask before the APIC core issues EOI. The driver runs with ordinary
        // thread scheduling and rearms only after servicing the device.
        if (!irq::mask_from_interrupt(*pit.route))
            debug::panic("user-irq", "source masking failed");
        if (!pit.owner)
            return;
        ++pit.sequence;
        pit.pending = true;
    }
    pit.events.wake_all();
}

long unbind(int32_t owner, uint64_t token, bool cleanup) {
    pit.control.lock();
    Bsp bsp;
    {
        LockedIrq guard(pit.lock);
        if (pit.owner != owner || (!cleanup && token != handle())) {
            pit.control.unlock();
            return cleanup ? 0 : -TU_EBADF;
        }
    }
    irq::mask(*pit.route);
    // Mode 0 leaves the PIT one-shot and inactive after its current count.
    // Draining removes callback ownership; stable binding storage also absorbs
    // any late controller vector without a freed process pointer.
    while (!irq::retire(*pit.route))
        thread::yield();
    {
        LockedIrq guard(pit.lock);
        pit.owner = 0;
        pit.pending = false;
        pit.delivered = 0;
    }
    pit.events.wake_all();
    pit.control.unlock();
    return 0;
}
}

long irq_call(int operation, uint64_t a, uint64_t b, uint64_t c) {
    auto& p = *current_task()->process;
    // Dropping authority must not prevent release of an already-owned binding.
    if (operation != TU_IRQ_UNBIND && !authorized(p))
        return -TU_EPERM;
    if (operation == TU_IRQ_BIND) {
        if (a != TU_DEVICE_PIT || b)
            return -TU_EINVAL;
        pit.control.lock();
        Bsp bsp;
        {
            LockedIrq guard(pit.lock);
            if (pit.owner) {
                pit.control.unlock();
                return -TU_EBUSY;
            }
            if (pit.generation == INT32_MAX) {
                pit.control.unlock();
                return -TU_EAGAIN;
            }
        }
        uint32_t gsi = 0;
        uint16_t flags = 0;
        for (size_t i = 0; i < acpi::platform().override_count; ++i)
            if (acpi::platform().overrides[i].source == 0) {
                gsi = acpi::platform().overrides[i].gsi.value;
                flags = acpi::platform().overrides[i].flags;
            }
        if (((flags >> 2) & 3) == 3) {
            pit.control.unlock();
            return -TU_EIO;
        }
        pit.route = irq::create({gsi}, false, (flags & 3) == 3, interrupt, nullptr);
        if (!pit.route) {
            pit.control.unlock();
            return -TU_EBUSY;
        }
        {
            LockedIrq guard(pit.lock);
            ++pit.generation;
            pit.owner = p.pid;
            pit.pending = false;
            pit.delivered = 0;
        }
        const auto token = handle();
        if (!irq::unmask(*pit.route))
            debug::panic("user-irq", "initial unmask failed");
        pit.control.unlock();
        return long(token);
    }
    if (operation == TU_IRQ_UNBIND)
        return unbind(p.pid, a, false);
    if (operation == TU_IRQ_WAIT) {
        for (;;) {
            tunix_irq_event event{};
            {
                LockedIrq guard(pit.lock);
                if (pit.owner != p.pid || a != handle())
                    return -TU_EBADF;
                if (pit.pending) {
                    event = {pit.sequence, pit.route->gsi.value, 0};
                }
            }
            if (event.sequence) {
                if (!copy_to(*p.space, b, &event, sizeof(event)))
                    return -TU_EFAULT;
                LockedIrq guard(pit.lock);
                if (pit.owner != p.pid || a != handle())
                    return -TU_EBADF;
                pit.delivered = event.sequence;
                return 0;
            }

            struct Query {
                int32_t pid;
                uint64_t token;
            } query{p.pid, a};

            const auto result = pit.events.wait(
                [](void* pointer) {
                    auto& q = *static_cast<Query*>(pointer);
                    LockedIrq guard(pit.lock);
                    return pit.owner != q.pid || handle() != q.token || pit.pending;
                },
                &query, UINT64_MAX, true);
            if (result == thread::WaitResult::interrupted)
                return -TU_EINTR;
        }
    }
    if (operation == TU_IRQ_ACK) {
        pit.control.lock();
        Bsp bsp;
        {
            LockedIrq guard(pit.lock);
            if (pit.owner != p.pid || a != handle()) {
                pit.control.unlock();
                return -TU_EBADF;
            }
            if (!pit.pending || b != pit.sequence || b != pit.delivered) {
                pit.control.unlock();
                return -TU_EINVAL;
            }
            pit.pending = false;
            pit.delivered = 0;
        }
        const auto ok = irq::unmask(*pit.route);
        pit.control.unlock();
        return ok ? 0 : -TU_EIO;
    }
    if (operation == TU_DEVICE_WRITE8 || operation == TU_DEVICE_READ8) {
        if (a != TU_DEVICE_PIT || b < 0x40 || b > 0x43 || c > 255)
            return -TU_EINVAL;
        pit.control.lock();
        bool owner;
        {
            LockedIrq guard(pit.lock);
            owner = pit.owner == p.pid;
        }
        if (!owner) {
            pit.control.unlock();
            return -TU_EPERM;
        }
        long result = 0;
        if (operation == TU_DEVICE_WRITE8)
            x86::out8(uint16_t(b), uint8_t(c));
        else
            result = x86::in8(uint16_t(b));
        pit.control.unlock();
        return result;
    }
    return -TU_ENOSYS;
}

void release_interrupts(int32_t pid) {
    unbind(pid, 0, true);
}

void wake_irq_waiters() {
    pit.events.wake_all();
}
}
