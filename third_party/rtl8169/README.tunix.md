# Realtek RTL8168H firmware

| Firmware identity | Value |
| --- | --- |
| Payload | `rtl_nic/rtl8168h-2.fw`, version 0.0.2, 976 bytes |
| linux-firmware revision | [748e967e81720624b184b99e287f149a643146e3](https://kernel.googlesource.com/pub/scm/linux/kernel/git/firmware/linux-firmware/+/748e967e81720624b184b99e287f149a643146e3/rtl_nic/rtl8168h-2.fw) |
| SHA-256 | `0b4beab008e308f28296c13188ee23edfeff7d865e398a7ade170495c8cec7e6` |

The unchanged payload matches the decompressed firmware reported by Linux on
the development N100.

The corresponding WHENCE section supplies the permission reproduced verbatim in
LICENSE.firmware. This separate firmware data is not relicensed under Tunix's GPL.
Retain its notice with redistribution. The userspace driver interprets bounded
PHY/MAC patch commands; it does not execute this data as host CPU instructions.
Native application/PHY qualification is recorded separately in docs/rtl8169.md.
