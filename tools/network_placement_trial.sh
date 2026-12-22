#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

# Run from Tunix as an administrator. The peer serves /bulk (128 MiB) and /probe.
set -eu
peer=${1:?usage: network_placement_trial.sh http://wired-host:port}
work=$(mktemp -d)
case ${NETWORK_COMPARE:-placement} in
    placement) knob=net.tcp.queue_placement ;;
    batch) knob=net.tcp.consume_batch ;;
    *) echo 'NETWORK_COMPARE must be placement or batch' >&2; exit 2 ;;
esac
original=$(sysctl "$knob")
profile=$(sysctl net.profile)
cleanup() {
    sysctl "$knob=${original##* }" "net.profile=${profile##* }" >/dev/null
    rm -r "$work"
}
trap cleanup EXIT
snap() {
    nic-info --counters
    for k in tcp_nic_same_owner tcp_nic_cross_owner tcp_peer_batches tcp_peer_segments \
             tcp_peer_publish_ticks tcp_peer_consume_ticks kernel_wait_calls kernel_parked_waits kernel_wake_calls waits \
             wait_changed_scan wait_briefs wait_changed_after_brief wait_phase_samples wait_scan_ns \
             wait_brief_ns wait_rescan_arm_ns wait_syscall_ns wait_disarm_ns wait_syscall_samples wait_phase_clock_ns \
             wait_kernel_samples wait_setup_ns wait_retirement_ns wait_kernel_clock_ns; do
        sysctl "net.profile_$k"
    done
    for k in peer_publish peer_consume worker_wait worker_notify; do
        sysctl "net.profile_${k}_samples" "net.profile_${k}_cpu_ns" "net.profile_${k}_clock_ns"
    done
    if [[ -n ${CPU_SAMPLE:-} ]]; then "$CPU_SAMPLE"; fi
}
fetch() {
    curl --fail --silent --show-error --max-time 90 -o /dev/null \
        -w '%{size_download} %{time_total}\n' "$peer/$1"
}
sysctl "net.profile=${NETWORK_PROFILE:-1}" >/dev/null
# Reverse the order on the second pass to expose drift.
for mode in 0 1 1 0; do
    sysctl "$knob=$mode" >/dev/null
    for load in single single single single concurrent mixed; do
        echo "BEGIN mode=$mode load=$load"
        snap
        n=1
        [[ $load == single ]] || n=4
        # Keep the bulk children's wait statuses in their own shell. The
        # probe loop can launch many short-lived processes during one transfer.
        (
            pids=()
            for ((i=0; i<n; i++)); do
                fetch bulk > "$work/bulk$i" &
                pids+=("$!")
            done
            for pid in "${pids[@]}"; do wait "$pid"; done
        ) &
        group=$!
        if [[ $load == mixed ]]; then
            while kill -0 "$group" 2>/dev/null; do
                printf 'probe '
                fetch probe
            done
        fi
        wait "$group"
        for ((i=0; i<n; i++)); do
            read -r size elapsed < "$work/bulk$i"
            [[ $size == 134217728 ]]
            echo "bulk $size $elapsed"
        done
        snap
        echo END
    done
done
