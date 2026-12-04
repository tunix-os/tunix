# N100 physical handoff checkpoint

The AZW MINI S / Intel N100 completed a controlled VT-d takeover while keeping its firmware framebuffer visible. This page records that first activation. For today's admission sequence, see [boot hardware discovery](hardware-discovery.md). The [N100 hardware report](n100-hardware.md) covers later USB, storage, power and device qualification.

## Decisions

The board's DMAR lacked `DMA_CTRL_PLATFORM_OPT_IN_FLAG`. The qualification profile therefore stopped the reviewed controllers, mapped only verified graphics backing, blocked other DMA and retained protection and backing on unexpected traffic. It issued no physical userspace device grant.

## Completed

| Before enabling translation | Evidence or action |
| --- | --- |
| Graphics | The reserved boot map and 8-MiB GGTT survey agreed on `[0x7c000000,0x80800000)`. All 16,384 present entries lay inside the range and covered the framebuffer. GPU requester extensions and NVMe ARI were disabled. |
| Controller state | Both xHCI controllers halted. LPSS reached D3hot with decode off. NVMe was enabled and ready. Unassigned LPSS apertures were accepted only in the reviewed powered-down state. |
| PCI and interrupts | The provider claimed the reviewed BAR extents, paused AML, stopped endpoints before bridges and masked PCI and HPET sources. The configuration-only host function retained its observed command value of 6 and received no DMA context. |
| Remappers | The planner rechecked whole-platform readiness before either engine consumed it. The graphics unit received its second-level, context and root tables before translation. SCI resumed after remapping. |

The surveys (`c773906`) and shutdown/table preparation (`3827e06`) are available in Git. See [controller protocols](platform-drivers.md) for code ownership.

## Validation / current state

| Native observation | Result on this boot |
| --- | --- |
| VT-d registers | Both engines reported `GSTS=c4000000` after translation and `GSTS=c7000000` after interrupt remapping. |
| Display and userspace | The framebuffer remained visible through replay and userspace startup. Linkr recording `zajdx9wx` supplied the readbacks on a system without serial capture. |
| WAITPKG | Timing and the strict post-store-fence wake test passed. Common-TSC qualification runs independently on each boot. |

The HPET handoff initially checked routing selector bit 14, which is hardwired on for message-only timers. `drivers/timer/hpet_handoff.cpp` clears and verifies interrupt-enable bit 2 while preserving routes and the counter. Host ASan/UBSan failure and immutability tests, QEMU diagnostic preflight and the controller, graphics, table, takeover, Intel fault and AMD UEFI regressions passed.

Payload SHA-256: `5785432889c3546dd141ab36ec4d8e9d1da3182b4a63557995f8b931c0765c8f`. The run establishes this restricted handoff. SMM behavior, injected forbidden DMA, extended runs and reuse by native drivers each require separate evidence.
