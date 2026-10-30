# N100 physical handoff checkpoint

Objective: enable and validate VT-d on the AZW MINI S / Intel N100 while keeping
firmware scanout alive, then replace this temporary arrangement with a native
graphics driver behind Tunix service isolation. Do not stop at diagnostics alone.

## Decisions

- User approved board-specific fail-stop qualification despite absent DMAR
  DMA_CTRL_PLATFORM_OPT_IN_FLAG: stop reviewed controllers, preserve only checked
  graphics backing, block other traffic, halt with protection/backing retained on
  unexpected DMA. This is not a proof of every SMM path or general assignment.
- Keep controller protocols under `kernel/drivers/`, board policy/quirks under
  `kernel/platform/`, and generic scope/tables/queues in `kernel/iommu/`.
- Capture through Linkr; no serial or native USB keyboard. User resets to Linux
  when another payload is needed. Transcribe useful evidence, preserve concise
  verified results in docs, then delete screenshots and obsolete OCR data.

## Completed

- Native WAITPKG timing and strict post-store-fence wake qualification passed.
  Common TSC may still conservatively reject an individual boot. See hardware doc.
- Graphics configuration, reserved boot-map coverage and 8-MiB GGTT survey agree:
  exact [0x7c000000,0x80800000), 16,384 present entries, no outside/unsupported or
  missing framebuffer mappings. GPU requester extensions and NVMe ARI are disabled.
- Native controllers: both xHCI halted; LPSS D3hot; NVMe enabled/ready.
- `3827e06` commits shutdown protocols, reserved table builder and explicit
  physical takeover planning. Earlier native surveys are committed in `c773906`.
- Source organization and opt-in `N100_HANDOFF=1` provider are implemented. See `platform-drivers.md` for boundaries and exact source paths.
- Planner rechecks whole-platform readiness before either engine consumes it;
  engine prepopulates graphics second-level/context/root before TE. Configuration-
  only host function has a narrow BME exception but receives no DMA context.
- Board provider claims complete reviewed BAR extents under retained firmware
  ownership, pauses AML, stops endpoints before bridges, masks PCI/HPET sources,
  and resumes SCI only after remapping. No physical device/service grant added.

## Validation / current state

Controlled native activation SUCCEEDED with payload
`5785432889c3546dd141ab36ec4d8e9d1da3182b4a63557995f8b931c0765c8f`.
Recording `zajdx9wx` proves both VT-d engines enabled (GSTS c4000000), both
interrupt remappers enabled (GSTS c7000000), userspace startup and WAITPKG timing/
store-wake success with live framebuffer/replay. Exact readbacks and limits are
recorded in n100-hardware.md. No physical userspace device grants were issued.
The N100 remains in Tunix; no further reset is needed to preserve this result.

The blocker was HPET routing selector bit 14 being hardwired on for message-only
timers. drivers/timer/hpet_handoff.cpp now clears/verifies the actual interrupt
gate, bit 2, preserving routes/counter. ASan/UBSan failure/immutability tests and
diagnostic QEMU preflight pass. Earlier controller, graphics, reserved-table,
takeover, board-profile, Intel activation/fault and AMD UEFI regressions pass.

LPSS unassigned apertures remain supported only for reviewed D3hot/decode-off
functions. Host command 6 matched its discovery snapshot in the successful run.
All devices stay retained, graphics alone receives the exact reserved mapping.

The source organization, provider and fixes are recorded with the native activation
evidence; consult git history for the checkpoint commit.
HTTP staging server is stopped. Previous remote payload remains available as
.before-activation; default GRUB entry unchanged. Retain useful Linux PCI/AML
references and compact verified summaries. Both recordings were transcribed and
verified; screenshots and OCR scratch have been deleted.

Further qualification is distinct from this milestone: forbidden traffic/fault
injection on hardware, repeated/longer boots, SMM behavior, actual native drivers
and eventual service grants/reuse. Do not enable ordinary physical assignment or
broaden identity mappings based on this one controlled boot.
