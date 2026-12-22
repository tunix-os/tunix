// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <new>

namespace service::control {
constexpr uint64_t admission_retry_ns = 25000000ull;

/// Dispatcher-owned storage for one readiness snapshot.
struct PollArray {
    PollArray() = default;
    PollArray(const PollArray&) = delete;
    PollArray& operator=(const PollArray&) = delete;

    pollfd initial[16];
    pollfd* data = initial;
    size_t capacity = sizeof(initial) / sizeof(initial[0]);

    ~PollArray() {
        if (data != initial)
            free(data);
    }

    bool reserve(size_t count) {
        if (count <= capacity)
            return true;
        // Active records follow the architectural descriptor ceiling.
        const auto next = capacity * 2 < count ? count : capacity * 2;
        auto* storage =
            static_cast<pollfd*>(realloc(data == initial ? nullptr : data, next * sizeof(pollfd)));
        if (!storage)
            return false;
        if (data == initial)
            memcpy(storage, initial, sizeof(initial));
        data = storage;
        capacity = next;
        return true;
    }
};

/// Intrusive FIFO. The caller holds its queue lock for every operation.
template <class Job> class Jobs {
public:
    Jobs() = default;
    Jobs(const Jobs&) = delete;
    Jobs& operator=(const Jobs&) = delete;

    bool empty() const {
        return !first_;
    }

    void push(Job& job) {
        *tail_ = &job;
        job.job_link = tail_;
        tail_ = &job.next_job;
    }

    Job* pop() {
        auto* job = first_;
        remove(*job);
        return job;
    }

    void remove(Job& job) {
        *job.job_link = job.next_job;
        if (job.next_job)
            job.next_job->job_link = job.job_link;
        else
            tail_ = job.job_link;
        job.next_job = nullptr;
        job.job_link = nullptr;
    }

private:
    Job* first_ = nullptr;
    Job** tail_ = &first_;
};

/// Allocate one join record at a time, in step with real thread admission.
class Workers {
public:
    Workers() = default;
    Workers(const Workers&) = delete;
    Workers& operator=(const Workers&) = delete;

    int start(unsigned count, void* (*worker)(void*), void* context) {
        for (; started < count; ++started) {
            void* memory = malloc(sizeof(Worker));
            if (!memory)
                return ENOMEM;
            auto* record = new (memory) Worker{{}, threads_};
            if (const int error = pthread_create(&record->thread, nullptr, worker, context)) {
                free(record);
                return error;
            }
            threads_ = record;
        }
        return 0;
    }

    /// Call after publishing the stop condition and waking idle workers.
    int join() {
        int error = 0;
        while (threads_) {
            auto* record = threads_;
            threads_ = record->next;
            void* result = nullptr;
            const int joined = pthread_join(record->thread, &result);
            if (!error)
                error = joined ? joined : int(uintptr_t(result));
            free(record);
        }
        return error;
    }

    unsigned started = 0;

private:
    struct Worker {
        pthread_t thread;
        Worker* next;
    };

    Worker* threads_ = nullptr;
};
}
