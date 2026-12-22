# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Normal virtual platform and host-native wait profiles."""

import os
from pathlib import Path


GUEST_MEMORY_MIB = 8192


def native_wait_profile(profile=None):
    """Resolve the supported wait profile independently of the virtual IOMMU."""
    profile = os.environ.get('QEMU_WAIT', 'auto') if profile is None else profile
    if profile == 'auto':
        flags = next(line.partition(':')[2].split()
                     for line in Path('/proc/cpuinfo').read_text().splitlines()
                     if line.startswith('flags'))
        profile = 'mwaitx' if 'mwaitx' in flags else 'waitpkg'
    if profile not in ('mwaitx', 'waitpkg'):
        raise ValueError('QEMU_WAIT must be auto, mwaitx, or waitpkg')
    return profile


def native_wait_args(cpu, profile):
    """Require the selected CPUID feature through QEMU/KVM admission."""
    if profile == 'mwaitx':
        cpu += ',mwaitx=on,waitpkg=off,enforce=on'
    elif profile == 'waitpkg':
        cpu += ',mwaitx=off,waitpkg=on,enforce=on'
    else:
        raise ValueError(f'invalid native wait profile: {profile}')
    return ['-cpu', cpu, '-overcommit', 'cpu-pm=on' if profile == 'mwaitx' else 'cpu-pm=off']


def iommu_flags(vendor, handoff=True):
    if vendor == 'none':
        return []
    models = {
        'amd': 'amd-iommu,id=vi,dma-remap=on,intremap=on,xtsup=on,device-iotlb=off',
        'intel': 'intel-iommu,id=vi,intremap=on,device-iotlb=off',
    }
    result = ['-device', models[vendor]]
    if handoff:
        result += ['-fw_cfg', 'name=opt/tunix/iommu,string=q35-isolated-v1']
    return result
