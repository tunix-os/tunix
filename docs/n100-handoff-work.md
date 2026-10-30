# Native wait qualification and physical handoff work

User-approved work, 2026-10-30. Preserve the existing uncommitted bring-up work.
No physical remapping activation is authorized by a successful survey alone.

1. Add bounded diagnostic WAITPKG timer, expired-deadline, prechanged-word,
   OS-cap and cross-core store tests. Keep ordinary libc waits and the 4096-tick
   per-CPU cap unchanged. Require actual execution, stable CPU samples and
   sufficient cross-core evidence; report inconclusive results honestly.
2. Collect native results through Linkr, extract/verify text and delete images.
   Keep the test absent from normal boots. Include emulator fallback validation.
3. Survey validated DMAR engine apertures read-only: capabilities, global status,
   root/interrupt table pointers and fault status. Preserve active firmware tables.
4. Extend generic reserved-memory/routing and physical handoff planning with
   explicit firmware/display preservation and per-requester requirements. Tests
   must prove refusal for ambiguous ownership, unsupported devices and incomplete
   quiescence; do not invent broad identity mappings or clear BME indiscriminately.
5. Implement reviewed controller-specific quiescence and activation only after
   the observed hardware state and ownership policy are understood. Keep unknown
   devices/firmware obligations closed; resolve major policy choices with the user.

Evidence and remaining limits belong in docs/n100-hardware.md. This work note is
transient and should be removed once the stages are completed or superseded.

Progress: timing, OS-cap and strict post-store-fence cross-core wake checks
passed on the N100.
Read-only native surveys found both engines inactive. Observational RMRR routing
and alias inheritance are implemented/tested; the original activation refusal
remains. Controller-specific handoff and physical remapping activation remain.

Approved display policy: preserve firmware scanout temporarily in a kernel-owned
restricted graphics domain. Map only exact, validated reserved graphics backing;
no blanket identity map, implicit group sharing or userspace graphics grant.
Quiesce and block other devices through reviewed controller-specific providers.
A framebuffer-writing userspace service alone does not replace the firmware GPU
configuration or establish its DMA requirements. The intended replacement is a
native graphics/display driver with proper Tunix userspace service isolation,
explicit capabilities and kernel-controlled DMA/IRQ ownership.

The boot-map predicate now requires reserved coverage in both E820 and EFI maps,
rejecting usable, runtime, ACPI and MMIO descriptors, protection restrictions,
modules, framebuffer aliases, holes and contradictory descriptions. Diagnostics
report this necessary condition per RMRR. Passing is not graphics ownership:
provider validation must still establish actual stolen-memory bounds, exclude
all hardware/kernel extents, retain the whole group and prove the display's
complete DMA requirements before enabling translation. The existing activation
path still refuses physical handoff; its empty initial root cannot preserve an
active GPU. A future graphics root must be populated before translation starts.

The next read-only probe pairs GPU identity `8086:46d1` with host bridge
`8086:461c`, found through discovery rather than assumed BDFs. It samples each
configuration twice, rejects changes/read failures, and reports GGC, GPU BDSM,
assigned BAR values and host BDSM/BGSM/TSEGMB/TOLUD. The GPU DSM decoder reports
data backing only: it does not infer that an extra RMRR prefix is GGTT memory
or that scanout cannot reference other memory. Unknown identities are not probed.
Encoding references: [Linux v6.12 Intel register definitions](https://raw.githubusercontent.com/torvalds/linux/v6.12/include/drm/intel/i915_drm.h),
[early stolen-memory discovery](https://raw.githubusercontent.com/torvalds/linux/v6.12/arch/x86/kernel/early-quirks.c),
and [Intel Alder Lake host-bridge registers](https://edc.intel.com/content/www/de/de/design/publications/12th-generation-core-processor-datasheet-volume-2-of-2/d0-f0-host-bridge-and-dram-controller-host-bridge-dram-registers-part-2-register/).
`test-iommu-survey` covers transactionality, unstable fields, identity refusal and
stolen-size boundaries. The diagnostic UEFI VT-d regression passes on KVM.

The first native graphics probe passed the reserved-map gates: GGC `0x2c1`,
BDSM `0x7c800001`, BGSM `0x7c000001`, TOLUD `0x80800001`; the 8-MiB GTT plus
64-MiB data layout matches the 72-MiB RMRR exactly. See the hardware report.
The next diagnostic adds a bounded RO/UC GGTT scan after layout reconciliation.
For the reviewed 8-MiB GGTT configuration only, it maps BAR0+8 MiB, double-reads
entries with a 10-second deadline, and reports outside/unsupported translations
and absent framebuffer mappings. It retires the CPU alias and grants no DMA
permission. It does not read the adjacent GPU command registers or modify GTT
entries. Format/window references are [Linux v6.12 GGTT code](https://raw.githubusercontent.com/torvalds/linux/v6.12/drivers/gpu/drm/i915/gt/intel_ggtt.c)
and [Gen12 GGTT definitions](https://raw.githubusercontent.com/torvalds/linux/v6.12/drivers/gpu/drm/i915/gt/intel_gtt.h).
Even a clean scan is not atomic or proof against later SMM/firmware mutation.
Whole-group ownership, firmware release, controller-specific quiescence and
prepopulated-root activation remain required before physical translation.

The native GGTT probe completed: 16,384 present entries, zero outside/unsupported,
zero missing framebuffer entries; userspace/display survived. This completes the
initial reserved-layout and live-translation observation stage, not ownership
transfer. Both successful common-TSC/WAITPKG boots and a later conservative
round-trip rejection are recorded in the hardware report. Next implementation:
whole-group retained acquisition, device-specific quiescence and prepopulated
restricted-domain activation, preserving the present fail-closed physical gate.


Activation implementation continuation (user explicitly clarified the objective):
continue through actual native VT-d activation; standalone diagnostics are not the
completion condition. `c773906` commits the native WAITPKG/graphics survey work.
In-progress leaf protocols are `controller_handoff.cpp` (normal NVMe shutdown,
xHCI firmware semaphore/stop, retained failures), with sanitizer tests. They do
not confer ownership or certify whole-device DMA/IRQ retirement. The private
`ReservedTables` builder prepares exact 4-KiB identity leaves for up to 128 MiB of
reviewed reserved memory; it preserves unmapped neighbors, supports three/four
levels and retains allocated pages on failure. It still needs integration into
TakeoverPlan/Engine before translation publication.

Next dependent implementation: physical-provider policy with explicit RMRR and
inactive advanced-capability checks (keep virtual defaults strict), whole-group
claims/retention, controller/bridge/IRQ containment, prepopulated graphics-root
publication, then native activation/fault containment validation. Native controller
state capture is running from payload
`4a14a437fcb318eb1455a0f3983f95a47c1d3aa40d12c5140e52346c9731adfc`.
Linux's refreshed PCI report is `build/linkr/linux-pci-handoff.txt`; it supplies
identity/resource reference only, not firmware-left controller state.


The controller capture completed and reached userspace. See the native controller
state section of `n100-hardware.md`; text and verified JSON are retained and
screenshots removed. GPU requester extensions and NVMe ARI are disabled. USB is
halted; LPSS is D3hot; NVMe still needs normal shutdown.

`TakeoverPlan::prepare_physical` now separates trusted physical review from strict
virtual planning. It keeps one reserved requester per unit, rejects preserved
aliases, rechecks every member before consumption, and requires the complete
physical platform ready before the first engine consumes its plan. Engine setup
builds and flushes exact reserved second-level tables and their context/root
before SRTP/TE; the preserved requester cannot enroll as an ordinary DMA domain.
These are dormant mechanisms until a qualified board provider selects them.
Host sanitizer tests and diagnostic kernel compilation pass. QEMU UEFI Intel
normal, fault-containment, unmarked-profile refusal and unknown-device refusal
pass; the production GPR audit covers 171 objects. Fault testing exposed a stale
runner expectation: restore the worker fault-summary log and add per-requester
address/reason details before retained fail-stop. No native translation has yet
been enabled.

Pending policy question: DMAR flags lack DMA_CTRL_PLATFORM_OPT_IN_FLAG. The user
has been asked whether the initial provider should use board-specific fail-stop
qualification: stop reviewed controllers, preserve only validated graphics memory,
block other DMA, halt and retain protection/backing on unexpected firmware traffic.
This is an explicit qualification limit, not a proof covering every SMM path.
Do not silently substitute ExitBootServices for the missing assurance.

The user approved board-specific fail-stop qualification and restarted the N100
to Linux. Next: organize reusable controller protocols and board-specific policy
separately from the generic IOMMU runtime, then implement the N100 provider.
Obsolete OCR transcripts/frame indexes were deleted after preserving conclusions
in the hardware report. Compact verified JSON and current PCI/AML references remain.
