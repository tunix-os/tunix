# Alder Lake-P/N display firmware

These are the unchanged Alder Lake-P DMC payloads from linux-firmware
[20260410](https://gitlab.com/kernel-firmware/linux-firmware/-/tree/dc85ccedc9c973682fbcf4d628ca61174bcc3120/i915).
Linux i915 v6.12 selects them for the Alder Lake-P family, including Alder Lake-N.
The files are redistributable according to the upstream WHENCE entry and
[LICENSE.i915](LICENSE.i915). Tunix distributes that notice alongside the binaries.

| Installed path | DMC API/APB version | SHA-256 |
| --- | --- | --- |
| `/lib/firmware/i915/adlp_dmc.bin` | 2.20 | `3516de2e134ddcf3b319c75d2e437779fecbd58cbb77234bd6f297c544e92ccb` |
| `/lib/firmware/i915/adlp_dmc_ver2_16.bin` | 2.16 fallback | `2da482ea46a40e54c9ca3b54185959177f393eff98ece21acdac7eb6cacb0fcb` |

The firmware controls display power states. The inherited output and basic
modesetting paths use already active power wells and keep display deep idle
disabled.
