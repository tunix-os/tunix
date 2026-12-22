# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Emit a read-only Linux i915 reference capture for offline Tunix driver replay."""
import base64
import json
from pathlib import Path
import platform
import re


def text(path):
    try:
        return path.read_text().strip()
    except (OSError, UnicodeError):
        return None


def blob(path):
    try:
        return base64.b64encode(path.read_bytes()).decode()
    except OSError:
        return None


def capture(card):
    pci = (card / 'device').resolve()
    # debugfs uses the DRM primary minor; card numbering can start above zero.
    minor = (card / 'dev').read_text().strip().split(':')[1]
    debug = Path('/sys/kernel/debug/dri') / minor
    connectors = {}
    for port in sorted(card.parent.glob(card.name + '-*')):
        connectors[port.name[len(card.name) + 1:]] = {
            k: text(port / k) for k in ('status', 'enabled', 'modes')}
        connectors[port.name[len(card.name) + 1:]]['edid_base64'] = blob(port / 'edid')
    return dict(bdf=pci.name, pci={k: text(pci / k) for k in
                ('vendor', 'device', 'revision', 'subsystem_vendor', 'subsystem_device', 'resource')},
                drm_dev=text(card / 'dev'), connectors=connectors, config_base64=blob(pci / 'config'),
                vbt_base64=blob(debug / 'i915_vbt'), display=text(debug / 'i915_display_info'),
                atomic_state=text(debug / 'state'), capabilities=text(debug / 'i915_capabilities'),
                display_caps=text(debug / 'intel_display_caps'), dmc=text(debug / 'i915_dmc_info'),
                firmware={str(p.relative_to(debug)): text(p) for p in debug.glob('gt*/uc/*_info')
                          if p.name in ('guc_info', 'huc_info')},
                debug_files=sorted(p.name for p in debug.iterdir()) if debug.is_dir() else [])


if __name__ == '__main__':
    cards = [card for card in Path('/sys/class/drm').glob('card*')
             if re.fullmatch(r'card\d+', card.name) and
             (card / 'device/driver').resolve().name == 'i915']
    if not cards:
        raise SystemExit('no Linux DRM card bound to i915')
    print(json.dumps(dict(kernel=platform.release(), version=text(Path('/proc/version')),
                          cards=[capture(card) for card in cards]), indent=2))
