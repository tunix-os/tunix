// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

/* Tunix-side CPU_SAMPLE for network_placement_trial.sh. Build with native cc. */
#include <inttypes.h>
#include <stdio.h>
#include <tunix/process_info.h>

int main(void) {
    static struct tunix_process_query_v3 query;
    query.version = 3;
    query.bytes = sizeof(query);
    do {
        if (tunix_process_query_v3(&query)) {
            perror("tunix_process_query_v3");
            return 1;
        }
        for (unsigned i = 0; i < query.count; ++i) {
            const struct tunix_process_info_v2* process = &query.records[i].base;
            printf("cpu %s %d %" PRIu64 " %" PRIu64 "\n", process->base.name, process->base.pid,
                   process->user_ns, process->kernel_ns);
        }
    } while (query.count);
    return 0;
}
