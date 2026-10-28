# Platform integration continuation

User-approved order (2026-10-26): finish emulator qualification/documentation,
then normal hardware-service startup, then broaden ACPI/PCIe support. Native
_OSC ownership, hotplug, power management, suspend and wake are excluded.

## 1. Emulator coverage and documentation (complete)

- Independent AMD-Vi engines with real per-engine translation, interrupt tables,
  queues, faults and firmware scopes; preserve the existing single-engine model.
- BIOS/OVMF DMA/IRQ, independent queue pressure and per-unit fault containment.
- Live multi-segment discovery/acquisition/isolation coverage with actual separate
  configuration/DMA routing, not merely edited segment numbers in firmware.
- Reconcile outdated AMD status and distinguish functional coverage from physical
  qualification or measured performance. Validate/publish QEMU fixture changes
  before updating the pinned submodule commit.

## 2. Normal hardware-service startup (complete)

- Separate reviewed provider acquisition and grant initialization from test-only
  transactions; consume boot-owned IOMMU engines and retain ownership proofs.
- Controlled signed NIC startup through the existing init role and supervisor,
  including capability-scoped clients, replacement, rollback and containment.
- Keep test traffic isolated; normal startup must not require EDU test fixtures.
- Preserve explicit laboratory fault/queue hooks and regression profiles.

## 3. ACPI/PCIe support (complete within the reviewed virtual scope)

- Embedded-controller operation regions with bounded transactions and lifetime.
- Additional resource descriptors/windows and boot-time bridge/resource planning;
  retain unknown ownership and unsupported translation refusal.
- PCI INTx _PRT/link-device resolution, IRQ sharing and source retirement.
- No native _OSC control, hotplug, power management, suspend or wake changes.

Each stage needs production and debug BIOS/UEFI checks, applicable sanitizer and
GPR checks, negative ownership/lifetime tests, and required MWAITX, AUTO and
masked-fallback service checks. VM runs stay sequential. This document records
unfinished scope across sessions; no stage is complete merely because it builds.

Stage 1 evidence: AMD single-segment two-engine BIOS/OVMF matrix, twelve
AMD/Intel two-segment guest profiles, nine AMD and eight Intel qtests, host suite
and GPR audit passed. Logs: build/platform-next. QEMU fixture commit ba62245b8b
is published on tunix_dev_patches. This establishes emulator coverage only.

Stage 2 evidence: normal boot traffic/restart and production Bash capability
client passed AMD/Intel BIOS/OVMF (eight profiles); actual interactive Make
launcher passed both vendors. Shared EDU/NIC, queue, retirement, host/GPR and
required MWAITX/AUTO/PAUSE service regressions passed. Logs are under
build/platform-next/normal-nic-results.json and stage2-regressions.json.

Stage 3 completion (2026-10-28): EC protocol/runtime and QEMU
fixture, fixed Memory24/32 parsing, assigned INTx link resolution/shared kernel
handlers, and generic boot allocation with reviewed segment-one provider are in
the working tree. See docs/acpi-pci-runtime.md for exact bounds and tests. Host
suite/GPR, ACPI-disabled/discovery-only builds, twenty EC profiles, four remapped
INTx profiles, eight normal NIC profiles, four two-segment regressions, runtime/
queue and MWAITX/AUTO/masked-fallback checks passed. Logs:
build/platform-next/stage3-regressions.json and stage3-build-checks.json.

The older ACPI hardware runner exposed a serial-observation race: an expected
panic could be checked before its line finished. It now waits for the complete
line, detaches headless stdin, and captures command plus screen/QMP state on
failure. Intermittent pre-kernel firmware timeouts were also retained; extending
the deadline did not resolve them. The complete UEFI suite subsequently passed
at the original 45-second deadline with detached stdin; the exact firmware-stall
cause is not established. Evidence remains under build/platform-next.
Default self-test NIC boot passed AMD/Intel BIOS/OVMF (four profiles). Allocation
passed all sixteen live profiles, including unknown downstream functions refused
after bus publication with decoders/BME still off and claims retained. Final EC,
AMD and Intel qtests passed (2/9/8). The final host suite/GPR audit and diff checks
passed. build/platform-next/completion-evidence.json indexes the final evidence;
failed earlier attempts remain available rather than being relabeled as passes.

The integration builds on superproject baseline 5162490. The tested QEMU EC
fixture/tests are committed and published as 91a15a774c on tunix_dev_patches;
the superproject pins that revision. Preserve BUILD_DIR evidence when continuing
the investigation of intermittent pre-kernel firmware stalls.
