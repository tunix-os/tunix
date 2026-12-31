# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Normal virtual platform and host-native wait profiles."""

import os
from pathlib import Path


GUEST_MEMORY_MIB = 8192


def gpu_aperture(model):
    """Optional guest BAR for GPU allocations, not preallocated guest RAM."""
    if model != 'virtio-vga-gl':
        return {}
    size = os.environ.get('QEMU_GPU_HOSTMEM', '1G')
    if size == '0':
        return {}
    if len(size) < 2 or size[-1] not in 'MG' or not size[:-1].isascii() or not size[:-1].isdecimal():
        raise ValueError('QEMU_GPU_HOSTMEM must be 0 or a power-of-two size in M or G')
    length = int(size[:-1]) << (20 if size[-1] == 'M' else 30)
    if not length or length >= 1 << 64 or length & (length - 1):
        raise ValueError('QEMU_GPU_HOSTMEM must be a power of two fitting a 64-bit BAR')
    return dict(blob=True, hostmem=length)


def gpu_device_options(model):
    """VirGL host transport options, independent of the optional buffer BAR."""
    if model != 'virtio-vga-gl':
        return {}
    event = os.environ.get('QEMU_GPU_IOEVENTFD', '1')
    if event not in ('0', '1'):
        raise ValueError('QEMU_GPU_IOEVENTFD must be 0 or 1')
    return dict(gpu_aperture(model), ioeventfd=event == '1')


def gpu_device_suffix(model):
    """Match JSON display devices when QEMU takes comma-separated options."""
    def value(option):
        return ('on' if option else 'off') if isinstance(option, bool) else str(option)
    return ''.join(f',{key}={value(opt)}' for key, opt in gpu_device_options(model).items())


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
