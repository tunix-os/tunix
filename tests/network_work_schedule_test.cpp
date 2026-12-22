// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "userspace/services/network/runtime/work_schedule.hpp"
#include <assert.h>
#include "userspace/services/network/configuration/tuning_file.hpp"
#include <stdio.h>
#include <initializer_list>

using network::runtime::WorkSchedule;
using network::runtime::WorkSettings;

int main() {
    using network::configuration::TuningFile;
    TuningFile file;
    auto load = [&](const char* content) {
        auto* stream = tmpfile();
        assert(stream);
        assert(fputs(content, stream) >= 0);
        rewind(stream);
        const auto result = file.load(stream);
        fclose(stream);
        return result;
    };
    const char good[] =
        "# owner policy\n net.work.cross_items = 17 # batches\nnet.worker_batch=4\n";
    assert(load(good) && file.size() == 2);
    assert(!strcmp(file[0].name, "net.work.cross_items") && file[0].value == 17);
    for (const char* bad : {"net.x=-1", "net.x=18446744073709551616", "net.x=1\nnet.x=2",
                            "net.x=", "vm.x=1", "net.x=1 2", "net.X=2", "net.x=1; ls"}) {
        assert(!load(bad));
        assert(file.size() == 2 && file[0].value == 17);
    }
    assert(load("") && file.size() == 0);
    WorkSettings settings;
    for (unsigned k = 0; k < WorkSettings::count; ++k) {
        const auto& d = WorkSettings::descriptions[k];
        assert(settings.load(k) == d.initial);
        if (d.minimum)
            assert(!settings.set(k, d.minimum - 1));
        assert(!settings.set(k, uint64_t(d.maximum) + 1));
        assert(settings.load(k) == d.initial);
        assert(settings.set(k, d.minimum) && settings.load(k) == d.minimum);
        assert(settings.set(k, d.maximum) && settings.load(k) == d.maximum);
    }
    assert(!settings.set(WorkSettings::count, 1));

    // Every source and work class progresses with a one-item total budget,
    // including under perpetually full producer queues. No N*batch allowance.
    for (unsigned owners : {1u, 2u, 4u, 8u, 16u}) {
        WorkSchedule scheduler;
        unsigned visits[80]{}, timers = 0;
        for (unsigned turn = 0; turn < owners * 5 * 3; ++turn) {
            const auto result = scheduler.run(
                owners * 5, 1, 1,
                [&](unsigned lane, unsigned) {
                    ++visits[lane];
                    return true;
                },
                [&] {
                    ++timers;
                    return false;
                });
            assert(result.items == 1 && result.limited);
        }
        for (unsigned lane = 0; lane < owners * 5; ++lane)
            assert(visits[lane] == 3);
        assert(timers == owners * 5 * 3);
    }

    WorkSchedule scheduler;
    unsigned callbacks = 0, timers = 0;
    auto result = scheduler.run(
        80, 4096, 7,
        [&](unsigned lane, unsigned) {
            ++callbacks;
            return lane == 79;
        },
        [&] {
            ++timers;
            return timers == 2;
        });
    assert(result.limited && result.items == 14 && timers == 2);
    assert(callbacks <= 80 * 14);
    // Time/item exhaustion forces a rescan without needing another producer edge.
    unsigned queued = 3;
    result = scheduler.run(
        80, 1, 32,
        [&](unsigned, unsigned) {
            if (!queued)
                return false;
            --queued;
            return true;
        },
        [] { return false; });
    assert(result.limited && queued == 2);
    result = scheduler.run(
        80, 10, 32,
        [&](unsigned, unsigned) {
            if (!queued)
                return false;
            --queued;
            return true;
        },
        [] { return false; });
    assert(!result.limited && result.items == 2 && !queued);
    result = scheduler.run(
        80, 1, 1, [](unsigned, unsigned) { return false; },
        [] {
            assert(false);
            return false;
        });
    assert(!result.items && !result.limited);
    timers = 0;
    result = scheduler.run(
        3, 10, 4, [](unsigned, unsigned budget) { return budget; },
        [&] {
            ++timers;
            return false;
        });
    assert(result.limited && result.items == 10 && timers == 2);
    puts(
        "network work schedule: bounded total credit, hot-lane fairness and timer checkpoints passed");
}
