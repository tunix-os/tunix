#include <kernel/acpi_runtime.hpp>
#if TUNIX_ACPI_NAMESPACE
#include <kernel/wait.hpp>
#include <kernel/debug.hpp>
#include <kernel/cpu.hpp>
#include <kernel/console.hpp>
#include <uacpi/kernel_api.h>
#include <new>

namespace {
using namespace kernel;

struct Work {
    Work* next = nullptr;
    uacpi_work_handler handler = nullptr;
    uacpi_handle context = nullptr;
    bool pending = false;
};

struct Queue {
    SpinLock lock;
    Work *head = nullptr, *tail = nullptr;
    thread::WaitQueue wake;
    thread::Thread* worker = nullptr;
    bool stop = false;
};

Queue queues[2];
uint64_t outstanding;
thread::WaitQueue drained;
bool started;

SpinLock log_lock;
char logs[16][256];
unsigned log_head, log_count;
uint64_t lost_logs;
bool log_scheduled;
Work log_work;

void flush_logs(void*) {
    for (unsigned i = 0; i < 16; ++i) {
        char message[256];
        uint64_t lost;
        {
            LockedIrq guard(log_lock);
            if (!log_count) {
                log_scheduled = false;
                return;
            }
            for (size_t j = 0; j < sizeof(message); ++j) {
                message[j] = logs[log_head][j];
            }
            log_head = (log_head + 1) % 16;
            --log_count;
            lost = lost_logs;
            lost_logs = 0;
        }
        console::printf("acpi-aml: %s", message);
        if (lost) {
            KLOG(warning, "acpi", "IRQ log records dropped=%u", lost);
        }
    }
    {
        LockedIrq guard(log_lock);
        if (!log_count) {
            log_scheduled = false;
            return;
        }
    }
    // Bounded batches allow other notification work to progress during a storm.
    uacpi_kernel_schedule_work(UACPI_WORK_NOTIFICATION, &log_work, flush_logs, nullptr);
}

bool available(void* context) {
    auto& q = *static_cast<Queue*>(context);
    LockedIrq guard(q.lock);
    return q.head || q.stop;
}

bool empty(void*) {
    return __atomic_load_n(&outstanding, __ATOMIC_ACQUIRE) == 0;
}

void run(void* context) {
    thread::verify_migratable_worker("acpi-work");
    auto& q = *static_cast<Queue*>(context);
    for (;;) {
        if (q.wake.wait(available, &q) != thread::WaitResult::ready) {
            debug::panic("acpi-work", "worker wait failed");
        }
        uacpi_work_handler handler;
        uacpi_handle argument;
        {
            LockedIrq guard(q.lock);
            if (!q.head) {
                if (q.stop) {
                    return;
                }
                continue;
            }
            auto* work = q.head;
            q.head = work->next;
            if (!q.head) {
                q.tail = nullptr;
            }
            handler = work->handler;
            argument = work->context;
            work->next = nullptr;
            work->pending = false;
        }
        // uACPI permits this callback to free/requeue its own item. Never touch
        // the item again, even to release execution ownership after return.
        handler(argument);
        if (TUNIX_ACPI_RUNTIME_TEST && &q == &queues[0]) {
            KLOG(info, "acpi", "GPE worker callback completed");
        }
        __atomic_sub_fetch(&outstanding, uint64_t(1), __ATOMIC_RELEASE);
        drained.wake_all();
    }
}
}

namespace kernel::acpi {
void defer_runtime_log(const char* message) {
    if (!started) {
        debug::panic("acpi", "IRQ log before worker publication");
    }
    bool schedule = false;
    {
        LockedIrq guard(log_lock);
        if (log_count == 16) {
            ++lost_logs;
        } else {
            auto* destination = logs[(log_head + log_count) % 16];
            size_t i = 0;
            for (; i < 255 && message[i]; ++i) {
                destination[i] = message[i];
            }
            destination[i] = 0;
            ++log_count;
        }
        if (!log_scheduled) {
            log_scheduled = true;
            schedule = true;
        }
    }
    if (schedule) {
        uacpi_kernel_schedule_work(UACPI_WORK_NOTIFICATION, &log_work, flush_logs, nullptr);
    }
}

bool start_runtime_work() {
    if (started) {
        return true;
    }
    for (auto& q : queues) {
        q.stop = false;
        q.worker = thread::create(run, &q);
        if (!q.worker) {
            stop_runtime_work();
            return false;
        }
    }
    started = true;
    return true;
}

void stop_runtime_work() {
    if (!empty(nullptr)) {
        debug::panic("acpi-work", "stop with pending work");
    }
    for (auto& q : queues) {
        if (!q.worker) {
            continue;
        }
        {
            LockedIrq guard(q.lock);
            q.stop = true;
        }
        q.wake.wake_all();
        if (thread::join(*q.worker) != thread::WaitResult::ready || !thread::reap(*q.worker)) {
            debug::panic("acpi-work", "worker retirement failed");
        }
        q.worker = nullptr;
    }
    started = false;
}

uint64_t runtime_work_pending() {
    return __atomic_load_n(&outstanding, __ATOMIC_ACQUIRE);
}
}

extern "C" {
uacpi_handle uacpi_kernel_create_work_item() {
    if (!started) {
        return nullptr;
    }
    auto* storage = uacpi_kernel_alloc(sizeof(Work));
    return storage ? new (storage) Work : nullptr;
}

void uacpi_kernel_free_work_item(uacpi_handle handle) {
    auto* work = static_cast<Work*>(handle);
    if (work->pending) {
        debug::panic("acpi-work", "free of queued item");
    }
    work->~Work();
    uacpi_kernel_free(work);
}

void uacpi_kernel_schedule_work(uacpi_work_type type, uacpi_handle handle,
                                uacpi_work_handler handler, uacpi_handle context) {
    if (!started || !handle || !handler ||
        (type != UACPI_WORK_GPE_EXECUTION && type != UACPI_WORK_NOTIFICATION)) {
        debug::panic("acpi-work", "invalid work submission");
    }
    auto& q = queues[type == UACPI_WORK_GPE_EXECUTION ? 0 : 1];
    auto& work = *static_cast<Work*>(handle);
    {
        LockedIrq guard(q.lock);
        if (work.pending || q.stop) {
            debug::panic("acpi-work", "duplicate or closed submission");
        }
        work.handler = handler;
        work.context = context;
        work.next = nullptr;
        work.pending = true;
        __atomic_add_fetch(&outstanding, uint64_t(1), __ATOMIC_RELEASE);
        if (q.tail) {
            q.tail->next = &work;
        } else {
            q.head = &work;
        }
        q.tail = &work;
    }
    q.wake.wake_one();
}

uacpi_status uacpi_kernel_wait_for_work_completion() {
    // uACPI requires IRQ producers to finish before draining deferred work.
    // Admission from callbacks stays open to include transitive submissions.
    if (!kernel::acpi::synchronize_runtime_interrupts()) {
        return UACPI_STATUS_INTERNAL_ERROR;
    }
    if (empty(nullptr)) {
        return UACPI_STATUS_OK;
    }
    return drained.wait(empty, nullptr) == thread::WaitResult::ready ? UACPI_STATUS_OK
                                                                     : UACPI_STATUS_INTERNAL_ERROR;
}
}

namespace kernel::acpi {
namespace {
struct WorkTest {
    uacpi_handle item;
    unsigned calls;
};

void callback(void* context) {
    auto& test = *static_cast<WorkTest*>(context);
    ++test.calls;
    if (test.calls < 32) {
        uacpi_kernel_schedule_work(UACPI_WORK_GPE_EXECUTION, test.item, callback, &test);
    } else {
        uacpi_kernel_free_work_item(test.item);
        test.item = nullptr;
    }
}
}

bool runtime_work_self_test() {
    WorkTest test{uacpi_kernel_create_work_item(), 0};
    if (!test.item) {
        return false;
    }
    uacpi_kernel_schedule_work(UACPI_WORK_GPE_EXECUTION, test.item, callback, &test);
    if (uacpi_kernel_wait_for_work_completion() != UACPI_STATUS_OK || test.item ||
        test.calls != 32) {
        return false;
    }
    KLOG(info, "acpi", "work self-requeue/free and transitive drain passed");
    return true;
}
}
#endif
