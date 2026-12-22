# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Shared Q35 single-display fixture for firmware scanout qualification."""

# Suppress Q35's implicit VGA. Use software 2D and advertise one 1080p output.
DEVICE = ['-vga', 'none', '-device',
          'virtio-vga,id=console-gpu,max_outputs=1,xres=1920,yres=1080']


def display_inventory(buses):
    """Check every PCI bus, so a second display behind a bridge fails the test."""
    displays = []

    def visit(devices, bus):
        for dev in devices:
            if dev['class_info']['class'] >> 8 == 3:
                displays.append(dict(bus=bus, slot=dev['slot'], function=dev['function'],
                                     qdev=dev['qdev_id'], **dev['id']))
            bridge = dev.get('pci_bridge', {})
            if 'devices' in bridge:
                visit(bridge['devices'], bridge['bus']['secondary'])

    for bus in buses:
        visit(bus['devices'], bus['bus'])
    if len(displays) != 1 or displays[0]['qdev'] != 'console-gpu' or (
            displays[0]['vendor'], displays[0]['device']) != (0x1af4, 0x1050):
        raise RuntimeError(f'unexpected PCI display inventory: {displays}')
    return displays
