#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

# Runs as root in the survey initramfs or under an installed Linux.
set -eu
umask 077
export LC_ALL=C PATH=/bin:/sbin:/usr/bin:/usr/sbin

if [ "$#" != 1 ] || [ ! -d "$1" ] || [ -L "$1" ]; then
    echo "Usage: $0 EXISTING_OUTPUT_DIRECTORY" >&2
    exit 2
fi
if [ "$(id -u)" != 0 ]; then
    echo 'The survey needs root to read firmware evidence.' >&2
    exit 2
fi

# mkdir keeps prior runs intact even if the RTC repeats a timestamp.
run=$(mktemp -d "$1/linux-$(date -u +%Y%m%dT%H%M%SZ)-XXXXXX")
cd "$run"
printf 'format=1\nos=linux\nphase=linux-live-kernel\n' > manifest
uname -a >> manifest
date -u >> manifest
cat /proc/cmdline > cmdline.txt
cat /proc/cpuinfo > cpuinfo.txt
cat /proc/iomem > iomem.txt

probe() {
    output=$1
    shift
    if "$@" > "$output" 2> "$output.stderr"; then
        printf '%s ok\n' "$output" >> manifest
    else
        printf '%s unavailable-or-partial\n' "$output" >> manifest
    fi
}

probe interrupts.txt cat /proc/interrupts
probe ioports.txt cat /proc/ioports
probe dmesg.txt dmesg
probe pci.txt lspci -Dnnvvk
probe pci-tree.txt lspci -Dnn -t

mkdir acpi
for table in /sys/firmware/acpi/tables/* /sys/firmware/acpi/tables/dynamic/*; do
    [ -f "$table" ] || continue
    case "$table" in */dynamic/*) name="dynamic-${table##*/}" ;; *) name=${table##*/} ;; esac
    if ! cat "$table" > "acpi/$name"; then
        printf 'acpi/%s unavailable-or-partial\n' "$name" >> manifest
    fi
done

# Useful firmware identifiers without collecting board serial numbers or UUIDs.
for field in sys_vendor product_name product_version board_vendor board_name board_version \
             bios_vendor bios_version bios_date; do
    path=/sys/class/dmi/id/$field
    [ -r "$path" ] || continue
    printf '%s=' "$field" >> dmi.txt
    cat "$path" >> dmi.txt
done

for cpu in /sys/devices/system/cpu/cpu[0-9]*; do
    [ -d "$cpu" ] || continue
    for field in online topology/physical_package_id topology/die_id topology/core_id \
                 topology/thread_siblings_list cache/index*/level cache/index*/type \
                 cache/index*/size cache/index*/shared_cpu_list; do
        # Expand cache index paths relative to this CPU.
        for path in "$cpu"/$field; do
            [ -r "$path" ] || continue
            printf '%s=' "${path#/sys/devices/system/cpu/}" >> topology.txt
            cat "$path" >> topology.txt
        done
    done
done

# PCI config reads are confined to lspci's normal capability inspection.
# Sysfs supplies topology and addresses from the running Linux driver's view.
for device in /sys/bus/pci/devices/*; do
    [ -d "$device" ] || continue
    {
        printf '\n[%s] %s\n' "${device##*/}" "$(readlink -f "$device")"
        for field in vendor device subsystem_vendor subsystem_device class revision \
                     irq local_cpulist reset_method firmware_node/path current_link_speed current_link_width resource; do
            [ -r "$device/$field" ] || continue
            printf '%s=\n' "$field"
            cat "$device/$field" || printf 'unavailable\n'
        done
        # Tie kernel IRQ numbers and their effective targets to a requester.
        for vector in "$device"/msi_irqs/*; do
            [ -r "$vector" ] || continue
            irq=${vector##*/}
            printf 'irq %s %s' "$irq" "$(cat "$vector")"
            affinity="/proc/irq/$irq/effective_affinity_list"
            if [ -r "$affinity" ]; then printf ' CPUs=%s' "$(cat "$affinity")"; fi
            printf '\n'
        done
        for link in driver iommu iommu_group; do
            [ -L "$device/$link" ] || continue
            printf '%s=%s\n' "$link" "$(readlink "$device/$link")"
        done
    } >> pci-sysfs.txt
done

: > iommu-groups.txt
for group in /sys/kernel/iommu_groups/*; do
    [ -d "$group" ] || continue
    for device in "$group"/devices/*; do
        [ -L "$device" ] || continue
        printf '%s %s\n' "${group##*/}" "${device##*/}" >> iommu-groups.txt
    done
    if [ -r "$group/type" ]; then
        printf '%s type=%s\n' "${group##*/}" "$(cat "$group/type")" >> iommu-groups.txt
    fi
    if [ -r "$group/reserved_regions" ]; then
        printf '\n[group %s]\n' "${group##*/}" >> iommu-reservations.txt
        cat "$group/reserved_regions" >> iommu-reservations.txt
    fi
done

# USB topology below the PCI controller, without USB strings or serial numbers.
for dev in /sys/bus/usb/devices/*; do
    [ -r "$dev/idVendor" ] || continue
    printf '%s %s:%s speed=%s\n' "$(readlink -f "$dev")" "$(cat "$dev/idVendor")" \
        "$(cat "$dev/idProduct")" "$(cat "$dev/speed")" >> usb-paths.txt
done

# Linux's retained EFI runtime descriptors are a subset of the boot-time map.
for desc in /sys/firmware/efi/runtime-map/*; do
    [ -d "$desc" ] || continue
    for field in type phys_addr num_pages attribute; do
        [ -r "$desc/$field" ] || continue
        printf '%s/%s=%s\n' "${desc##*/}" "$field" "$(cat "$desc/$field")" >> efi-runtime.txt
    done
done

# File names above come from fixed names and firmware sysfs names.
# Publish completion only after all regular output and its manifest are synced.
find . -type f ! -name SHA256SUMS -exec sha256sum {} + > SHA256SUMS
sha256sum -c SHA256SUMS > /dev/null
sync -f .
printf 'linux survey complete\n' > COMPLETE
sync -f .
printf 'Linux survey saved %s\n' "$run"
