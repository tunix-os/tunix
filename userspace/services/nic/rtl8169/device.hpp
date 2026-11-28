// SPDX-License-Identifier: GPL-2.0-only
// RTL8168H sequencing adapted from Linux v6.18 r8169_main.c/r8169_phy_config.c.
// Copyright (c) 2002 ShuChen <shuchen@realtek.com.tw>
// Copyright (c) 2003-2007 Francois Romieu <romieu@fr.zoreil.com>
// Copyright (c) a lot of people too. Please respect their work.
#pragma once
#include "firmware.hpp"
#include <tunix/hardware/rtl8169.hpp>
#include <time.h>
#include <stdio.h>
#include <errno.h>

extern "C" const uint8_t tunix_rtl8168h_firmware_start[], tunix_rtl8168h_firmware_end[];

namespace raw_nic::rtl8169 {
/** Cold, single-owner MAC/PHY initialization through the explicit whole-page
 * grant. No PCI/parent ASPM changes, eFuse writes or interrupt-route programming.
 * The kernel has reset the MAC and retained IOMMU/IRQ ownership. Initialization
 * must finish before START_IO; any failure exits into normal grant retirement.
 */
class Device {
    volatile uint8_t* r_;
    uint32_t patch_base_ = 0xa400;
    bool okay_ = true;
    uint64_t deadline_ = 0;
    const char* phase_ = "start";
    unsigned last_register_ = 0;

    static uint64_t now() {
        timespec t{};
        if (clock_gettime(CLOCK_MONOTONIC, &t))
            return 0;
        return uint64_t(t.tv_sec) * 1000000000 + t.tv_nsec;
    }

    uint8_t r8(unsigned at) {
        return r_[at];
    }

    uint16_t r16(unsigned at) {
        return *reinterpret_cast<volatile uint16_t*>(r_ + at);
    }

    uint32_t r32(unsigned at) {
        return *reinterpret_cast<volatile uint32_t*>(r_ + at);
    }

    void w8(unsigned at, uint8_t v) {
        if (okay_)
            r_[at] = v;
    }

    void w16(unsigned at, uint16_t v) {
        if (okay_)
            *reinterpret_cast<volatile uint16_t*>(r_ + at) = v;
    }

    void w32(unsigned at, uint32_t v) {
        if (okay_)
            *reinterpret_cast<volatile uint32_t*>(r_ + at) = v;
    }

    bool poll(unsigned at, uint32_t mask, bool high, unsigned width = 4) {
        last_register_ = at;
        const auto start = now();
        for (unsigned n = 0; okay_ && n < 10000; ++n) {
            const auto value = width == 1 ? uint32_t(r8(at)) : r32(at);
            if (value == (width == 1 ? 0xffu : UINT32_MAX))
                break;
            if (bool(value & mask) == high)
                return true;
            const auto t = now();
            if (t < start || t - start >= 100000000 || t >= deadline_)
                break;
            timespec pause{0, 100000};
            nanosleep(&pause, nullptr);
        }
        return okay_ = false;
    }

    uint16_t phy_read(uint32_t address) {
        if (address & 0xffff0001u) {
            okay_ = false;
            return 0;
        }
        w32(0xb8, address << 15);
        return poll(0xb8, 1u << 31, true) ? uint16_t(r32(0xb8)) : 0;
    }

    bool phy_write(uint32_t address, uint16_t data) {
        if (address & 0xffff0001u)
            return okay_ = false;
        w32(0xb8, 0x80000000u | (address << 15) | data);
        return poll(0xb8, 1u << 31, false);
    }

    uint16_t mac_read(unsigned address) {
        if (address & 0xffff0001u) {
            okay_ = false;
            return 0;
        }
        w32(0xb0, address << 15);
        return uint16_t(r32(0xb0));
    }

    void mac_write(unsigned address, uint16_t data) {
        if (address & 0xffff0001u) {
            okay_ = false;
            return;
        }
        w32(0xb0, 0x80000000u | (address << 15) | data);
    }

    void mac_modify(unsigned address, uint16_t clear, uint16_t set) {
        const auto value = mac_read(address);
        mac_write(address, (value & ~clear) | set);
    }

    uint32_t eri_read(unsigned address) {
        w32(0x74, 0xf000 | address);
        return poll(0x74, 1u << 31, true) ? r32(0x70) : 0;
    }

    void eri_write(unsigned address, uint32_t value, unsigned mask = 0xf) {
        w32(0x70, value);
        w32(0x74, 0x80000000u | (mask << 12) | address);
        (void)poll(0x74, 1u << 31, false);
    }

    void eri_modify(unsigned address, uint32_t clear, uint32_t set) {
        const auto value = eri_read(address);
        eri_write(address, (value & ~clear) | set);
    }

    void ephy_modify(unsigned address, uint16_t clear, uint16_t set) {
        w32(0x80, address << 16);
        if (!poll(0x80, 1u << 31, true))
            return;
        const auto value = uint16_t(r32(0x80));
        w32(0x80, 0x80000000u | (address << 16) | ((value & ~clear) | set));
        (void)poll(0x80, 1u << 31, false);
    }

    static unsigned phy_address(unsigned page, unsigned reg) {
        return page ? (page << 4) + 2 * (reg - 16) : 0xa400 + 2 * reg;
    }

    uint16_t paged_read(unsigned page, unsigned reg) {
        return phy_read(phy_address(page, reg));
    }

    void paged_write(unsigned page, unsigned reg, uint16_t value) {
        phy_write(phy_address(page, reg), value);
    }

    void paged_modify(unsigned page, unsigned reg, uint16_t clear, uint16_t set) {
        const auto value = paged_read(page, reg);
        paged_write(page, reg, (value & ~clear) | set);
    }

    void parameter(unsigned index, uint16_t clear, uint16_t set) {
        paged_write(0xa43, 0x13, index);
        paged_modify(0xa43, 0x14, clear, set);
    }

    bool phy_ready() {
        const auto start = now();
        for (unsigned n = 0; okay_ && n < 600; ++n) {
            if (!(phy_read(0xa400) & 0x8000))
                return true;
            if (!delay_ms(1) || now() - start >= 600000000)
                break;
        }
        return okay_ = false;
    }

    void configure_phy() {
        phase_ = "PHY power";
        // Leave NIC-local PLL available; firmware still owns parent ASPM policy.
        w8(0x6f, r8(0x6f) | 0xc0);
        phy_write(0xa400, 0x1140);
        phase_ = "PHY/MAC firmware";
        Firmware firmware;
        if (!firmware.open(tunix_rtl8168h_firmware_start,
                           size_t(tunix_rtl8168h_firmware_end - tunix_rtl8168h_firmware_start)) ||
            !firmware.run(*this)) {
            okay_ = false;
            return;
        }
        patch_base_ = 0xa400;
        if (!phy_ready())
            return;
        phase_ = "PHY calibration";
        parameter(0x808a, 0x003f, 0x000a);
        parameter(0x0811, 0, 0x0800);
        paged_modify(0xa42, 0x16, 0, 2);
        paged_modify(0xa44, 0x11, 0, 1u << 11);
        mac_write(0xdd02, 0x807d);
        const auto data1 = mac_read(0xdd02), data2 = mac_read(0xdd00);
        uint16_t offset = ((data2 >> 1) & 0x7ff8) | (data2 & 7);
        if (data1 & (1u << 7))
            offset |= 1u << 15;
        if (offset != 0xffff)
            paged_write(0xbcf, 0x16, offset);
        const auto rlen = paged_read(0xbcd, 0x16) & 15;
        const unsigned adjusted = rlen > 3 ? rlen - 3 : 0;
        paged_write(0xbcd, 0x17, adjusted | (adjusted << 4) | (adjusted << 8) | (adjusted << 12));
        paged_modify(0xa44, 0x11, 1u << 7, 0);
        paged_modify(0xa43, 0x10, 1, 0);
        paged_modify(0xa43, 0x10, 4, 0); // Disable ALDPS for this initial active profile.
        paged_modify(0xa43, 0x11, 0, 1u << 4);
        // IEEE MMD7 EEE advertisement: do not advertise an unimplemented LPI mode.
        paged_write(0, 13, 7);
        paged_write(0, 14, 60);
        paged_write(0, 13, 0x4007);
        paged_modify(0, 14, 6, 0);
        paged_write(0, 13, 0);
        // IEEE 802.3 symmetric PAUSE for normal-MTU full-duplex links.
        // Autonegotiation leaves flow control off when the partner declines.
        // The 8168H MAC FIFO watermarks are programmed in configure_mac().
        paged_write(0, 4, 0x01e1 | (1u << 10));
        paged_write(0, 9, 0x0200); // 1000BASE-T full duplex.
        paged_write(0, 0, 0x9140); // Standard PHY soft reset with autonegotiation enabled.
        (void)phy_ready();
        paged_write(0, 0, 0x1340); // Restart autonegotiation after reset/calibration.
    }

    void configure_mac() {
        phase_ = "MAC calibration";
        w8(0x50, 0xc0);
        // Linux's MAC-local ASPM controls remain disabled when the OS cannot
        // negotiate native ASPM ownership. Do not write PCI link control here.
        mac_modify(0xe092, 0x00ff, 0);
        w8(0x53, r8(0x53) & ~0x80);
        w8(0x56, r8(0x56) & ~1u);
        w16(0xe0, 0);
        ephy_modify(0x1e, 0x0800, 0x0001);
        ephy_modify(0x1d, 0, 0x0800);
        ephy_modify(0x05, 0xffff, 0x2089);
        ephy_modify(0x06, 0xffff, 0x5881);
        ephy_modify(0x04, 0xffff, 0x854a);
        ephy_modify(0x01, 0xffff, 0x068b);
        eri_write(0xc8, 0x00080002);
        eri_write(0xe8, 0x00100006);
        eri_write(0xcc, 0x38, 1);
        eri_write(0xd0, 0x48, 1);
        eri_modify(0xdc, 1, 0);
        eri_modify(0xdc, 0, 1); // Reset MAC packet filter.
        eri_modify(0xdc, 0, 0x001c);
        eri_write(0x5f0, 0x4f87, 3);
        w32(0xf0, r32(0xf0) & ~(1u << 19)); // Reopen RXDV after trusted stop.
        eri_write(0xc0, 0, 3);
        eri_write(0xb8, 0, 3);
        w8(0x1b, r8(0x1b) & ~7u);
        eri_modify(0x1b0, 0x1003, 0); // No EEE/LPI.
        w8(0xd0, r8(0xd0) & ~0xc0u);
        w8(0xf2, r8(0xf2) & ~0x40u);
        w8(0x54, r8(0x54) & ~2u);
        const auto saw = paged_read(0xc42, 0x13) & 0x3fff;
        if (saw)
            mac_modify(0xd412, 0x0fff, (16000000 / saw) & 0x0fff);
        mac_modify(0xe056, 0x00f0, 0);
        mac_modify(0xe052, 0x6000, 0x8008);
        mac_modify(0xe0d6, 0x01ff, 0x017f);
        mac_modify(0xd420, 0x0fff, 0x047f);
        mac_write(0xe63e, 1);
        mac_write(0xe63e, 0);
        mac_write(0xc094, 0);
        mac_write(0xc09e, 0);
        mac_modify(0xc0ac, 0, 0x1f80); // Events that let the NIC leave L1.
        w8(0xec, 0x27);
        w16(0xe2, 0); // Initial interrupt moderation is disabled.
        w16(0xda, 1518);
        w32(0x24, 0);
        w32(0x20, tunix::rtl8169::iova + tunix::rtl8169::tx_ring);
        w32(0xe8, 0);
        w32(0xe4, tunix::rtl8169::iova + tunix::rtl8169::rx_ring);
        w32(0x40, (3u << 24) | (7u << 8) | (1u << 7));
        // Accept multicast without promiscuous unicast. The service filters
        // memberships; MAR covers IPv6 solicited-node and DHCP groups as well.
        w32(0x08, UINT32_MAX);
        w32(0x0c, UINT32_MAX);
        w32(0x44, (1u << 15) | (1u << 14) | (7u << 8) | (1u << 11) | 0x0e);
        w8(0x50, 0);
        (void)r32(0x40); // Complete posted configuration before START_IO.
    }

public:
    explicit Device(void* registers) : r_(static_cast<volatile uint8_t*>(registers)) {}

    bool initialize() {
        if (!r_ || !tunix::rtl8169::supported_xid(r32(0x40)))
            return false;
        deadline_ = now() + 10000000000ull;
        (void)delay_ms(20);
        // Linux's cold probe exits firmware OOB mode before resetting the MAC.
        // Kernel reset alone does not release the shared MAC/PHY FIFO ownership.
        phase_ = "firmware OOB exit";
        w8(0x37, r8(0x37) & ~0x0c);
        (void)delay_ms(1);
        w8(0xd3, r8(0xd3) & ~0x80u);
        mac_modify(0xe8de, 0x4000, 0);
        (void)poll(0xd3, 2, true, 1);
        mac_modify(0xe8de, 0, 0x8000);
        (void)poll(0xd3, 2, true, 1);
        w8(0x37, 0x10);
        (void)poll(0x37, 0x10, false, 1);
        if (okay_)
            configure_phy();
        if (okay_)
            configure_mac();
        if (!okay_)
            dprintf(2, "rtl8169: initialization failed phase=%s register=0x%x\n", phase_,
                    last_register_);
        else
            dprintf(2, "rtl8169: XID=541 PHY/MAC initialized link=%u\n",
                    unsigned(bool(r8(0x6c) & 2)));
        return okay_;
    }

    bool delay_ms(unsigned ms) {
        const auto t = now();
        if (!t || t >= deadline_ || uint64_t(ms) * 1000000 >= deadline_ - t)
            return okay_ = false;
        timespec delay{time_t(ms / 1000), long(ms % 1000) * 1000000};
        while (nanosleep(&delay, &delay)) {
            if (errno != EINTR || now() >= deadline_)
                return okay_ = false;
        }
        return okay_ && now() < deadline_;
    }

    bool patch_live() {
        const auto t = now();
        return okay_ = okay_ && t && t < deadline_;
    }

    bool patch_write(bool mac, unsigned reg, uint16_t data) {
        if (reg > (mac ? 0xfffu : 31u))
            return okay_ = false;
        if (reg == 31) {
            patch_base_ = mac ? uint32_t(data) << 4 : (data ? uint32_t(data) << 4 : 0xa400);
            return true;
        }
        if (mac) {
            mac_write(patch_base_ + reg, data);
            return okay_;
        }
        if (patch_base_ != 0xa400 && reg < 16)
            return okay_ = false;
        return phy_write(patch_base_ + 2 * (patch_base_ == 0xa400 ? reg : reg - 16), data);
    }

    bool patch_read(bool mac, unsigned reg, uint16_t& data) {
        if (reg > (mac ? 0xfffu : 31u))
            return okay_ = false;
        if (reg == 31 && !mac) {
            data = patch_base_ == 0xa400 ? 0 : uint16_t(patch_base_ >> 4);
            return true;
        }
        if (mac) {
            data = mac_read(patch_base_ + reg);
            return okay_;
        }
        if (patch_base_ != 0xa400 && reg < 16)
            return okay_ = false;
        data = phy_read(patch_base_ + 2 * (patch_base_ == 0xa400 ? reg : reg - 16));
        return okay_;
    }
};
}
