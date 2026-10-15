#include "../userspace/libc/thread_internal.hpp"
#include <kernel/user_deadline.hpp>

static_assert(sizeof(pthread_t) == 8 && sizeof(pthread_key_t) == 8);
static_assert(sizeof(pthread_mutex_t) == 32 && alignof(pthread_mutex_t) == 8);
static_assert(sizeof(pthread_cond_t) == 64 && sizeof(pthread_rwlock_t) == 64);
static_assert(sizeof(pthread_attr_t) == 64 && sizeof(pthread_once_t) == 4);
static_assert(offsetof(tunix::thread::Control, prefix) == 0);
static_assert(offsetof(tunix_tcb_prefix, error) == 8);

int main() {
    using kernel::user::wait_deadline;
    uint64_t deadline = 0;
    if (!wait_deadline({1, 5}, 10, false, deadline) || deadline != 1000000015)
        return 1;
    if (!wait_deadline({1, 5}, UINT64_MAX, true, deadline) || deadline != 1000000005)
        return 2;
    if (wait_deadline({-1, 0}, 0, false, deadline) || wait_deadline({0, -1}, 0, false, deadline) ||
        wait_deadline({0, 1000000000}, 0, false, deadline) ||
        wait_deadline({INT64_MAX, 0}, 0, true, deadline))
        return 3;
    if (!wait_deadline({0, 0}, UINT64_MAX - 1, false, deadline) || deadline != UINT64_MAX - 1 ||
        wait_deadline({0, 1}, UINT64_MAX - 1, false, deadline) ||
        wait_deadline({0, 0}, UINT64_MAX, false, deadline))
        return 4;
    if (!wait_deadline({0, 0}, 100, true, deadline) || deadline != 0)
        return 5;
    pthread_mutex_t mutex = PTHREAD_MUTEX_INITIALIZER;
    pthread_cond_t condition = PTHREAD_COND_INITIALIZER;
    pthread_rwlock_t rwlock = PTHREAD_RWLOCK_INITIALIZER;
    pthread_once_t once = PTHREAD_ONCE_INIT;
    for (auto word : mutex.__opaque)
        if (word)
            return 6;
    for (auto word : condition.__opaque)
        if (word)
            return 7;
    for (auto word : rwlock.__opaque)
        if (word)
            return 8;
    return once ? 9 : 0;
}
