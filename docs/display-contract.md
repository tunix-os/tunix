# Native display contract v1

Display drivers publish connected outputs, revisioned timing identities, pixel
layouts and the render providers whose allocations they can import. Libc can
use a legacy reusable surface or enroll a pool of independently released
sources. The [portability qualification](display-portability-audit.md) covers
both lifetimes, multi-device selection and driver replacement.

The presentation wire format remains at v1. Drivers that implement this
interface use revision 4 of the `display` [driver SDK](tpkg.md#userspace-driver-packages).
This revision adds desktop mode checks, lease-local opens and withdrawal.
Rebuild and endorse external display drivers against the updated SDK. An
older display driver cannot enroll on this core.

The transport uses authenticated control endpoints for discovery and setup,
shared ordinary pixel pages for rendering and one producer per presentation
lane. The provider consumes a private snapshot of each command. No command
contains a CPU address, IOVA, register offset or caller-asserted rights.

| Operation | Authority and result |
|---|---|
| Enumerate | Query right. Return a provider-incarnation and inventory revision, then enumerate connectors and modes by cursor against that revision. A changed revision requires restarting enumeration. A mode ID identifies complete backend timings; equal dimensions need not identify equal modes. |
| Test mode | Modeset right for this output. Validate the exact advertised mode and primary plane format, pitch, extent and backend constraints. A successful test reserves nothing. |
| Prepare / commit | Require the same output lease and generation. Allocate and charge candidate scanout, mappings and device resources before touching the live output. Revalidate the generation and backend constraints at commit. Serialize commits per affected hardware resource. Publish mode and new generation only after confirmed activation. |
| Create surface | Grant the authorized renderer a writable shared object, sized and charged before publication. V1 uses little-endian linear XRGB8888 with byte stride. Zero backing before first grant. The grant covers only that surface. |
| Present | Require present authority on the enrolled lane and its exact surface. Validate output generation, surface extent and every damage rectangle before submission. Coalesce pending damage in the producer. Return backpressure when its surface is busy. |
| Complete | Identify the provider incarnation, output, generation, surface and submission token. Distinguish command acceptance, backing reusable and optional measured vblank. Reuse requires proof that all readers including active scanout have retired. |
| Revoke / unplug | Revoke the specific enrolled endpoint and coordinate its mapping withdrawal. Unplug separately closes output admission; reconnect publishes a fresh output identity. Keep backend pins and accounting through confirmed completion or device quiescence. Unknown hardware state retains backing. A replacement provider starts a fresh incarnation. |

The driver validates IDs against provider-owned records and resolves permissions
from the kernel-authenticated channel or mapping. A numeric token alone grants
nothing. Renderers may change their own pixels; drivers must treat their
contents as untrusted and keep DMA descriptors and control state inaccessible.
Grant render, present and modeset independently. A new lease must never expose
an old client's still-writable pages to another client.

During preparation failure, discard only private resources and keep the visible
mode and generation. Disconnect during preparation invalidates the candidate.
A hardware error after programming begins requires readback or recovery before
claiming the old state is active. Suppress further submissions while uncertain.
Driver death cancels client waits with an indeterminate submission outcome.
The terminal keeps canonical cells and repaints after fresh enrollment.

The G1 executable checks cover serialized owner-side geometry, admission and
completion rules. The G2 guest qualifies authenticated supervisor enrollment and protected DMA
on Q35. Each surface offer binds a reviewed pixel range to an accepted peer's
process and executable image. Overlapping offers fail before publication and
the grant's private queue pages cannot be lent. The allocator keeps the active
front's range occupied until the device retires it. See the
[display ownership rules](display-driver-plan.md#ownership-and-lifetime).

## Enrollment and owner ordering

Signed init authorizes the bootstrap console and delegates its replacement
GPU scope. For graphical logins, display-srv redeems the foreground session's
image-bound handoff and coordinates VT transitions. The kernel attests the process, executable image
and provider incarnation, enforces mapping ceilings, and owns final device
retirement. Bind each lane to its exact output, rights and admitted surfaces.

A child or replacement image enrolls afresh; inherited or revoked mappings
follow Tunix's inert service-binding rules. Pin provider-local records until
the last asynchronous reference retires. The C++ helper runs within that
trusted owner; none of its references or rights masks are wire inputs.
Terminal-srv writes its own surface and submits directly to the driver.
A logical owner may migrate between CPUs.

## Modeset transactions

The candidate identity is (provider incarnation, output identity, never-reused
transaction sequence). Prepare only after resolving advertised timings.
A detached reservation owns partial allocations and rolls them back on error.
The exact originating lease may abort a prepared candidate or submit it once.
Revalidate shared power, clock and bandwidth reservations under the affected
resource owners before issuing hardware work. Keep those slow-path reservations
out of ordinary presentation. Serialize state transitions on the output owner;
do slow allocations or waits outside shared locks.

| Event after submission | Output-owner action |
| --- | --- |
| Lease revoked or output unplugged | Close admission. Keep the candidate and last confirmed backing in the device ledger. |
| Matching backend confirms activation | Publish the active state. Retain displaced backing until its own release fence. A late success after disconnect updates physical ownership with admission still closed. |
| Definitive non-activation and drain | Discard the candidate. |
| Outcome uncertain | Keep the transaction submitted. Block another modeset until readback or proven quiescence. Ignore stale and duplicate completions. |
| Driver process exits | Retain kernel DMA backing. Destroy ownership records only after device retirement. |

### Desktop modes

The ordinary inventory describes what the next console owner can open.
A desktop change belongs to one presentation lease. It never rewrites
the console default. Providers advertise `TU_DISPLAY_DESKTOP_MODES` in
metadata to opt into the operations in `<tunix/display_desktop.h>`.

| Caller and operation | Contract |
| --- | --- |
| Compositor, `tunix_display_test_mode` | Check the grant, revision, output, timing, dimensions and presentation path. Return opaque monitor and connector hints for matching preferences. A successful test reserves no resources. |
| Compositor, `tunix_display_begin_mode` | After retiring the old lease, open the selected mode against the same revision. The provider checks the request again. Present a complete first frame using the negotiated GPU, pool or linear path. |
| Signed display policy, `tunix_display_withdraw_desktop` | Withdraw the failed preview owner's display connections by process incarnation. Normal retirement still has to finish before reuse. |

Honor `TU_DISPLAY_CUSTOM_MODE` only for dimensions on a timing that explicitly
offers it. VirtIO lists the viewer size and distinct usable resolutions from
its EDID. These are **size** choices. A virtual viewer controls presentation
cadence, so the driver reports no fixed refresh rate. The guest can also
request a custom size within the provider's buffer and scanout limits.
Intel checks the selected timing against its current, qualified sink modes.
Re-query after a topology change. An older timing ID cannot select a new sink.

## Presentation progress

Validate wire length before decoding a private list of rectangles. Every
rectangle must fit before accepting any part of the presentation. Full-surface
damage has no rectangles. Pool size follows charged memory and the backend's
reuse rules. For direct scanout, reserve enough surfaces to render a replacement
while the current front is pinned, or reject setup with insufficient resources.
A copying backend may signal reuse as soon as its last source read completes.
Expose vblank separately only where supported.

On writable acquisition, return the surface's last logical content generation.
Zero requires a full repaint. When alternating buffers the terminal replays
all accumulated damage since that particular generation, falling back to full
repaint if history was discarded. After a rejected or abandoned edit the
producer must restore or repaint affected pixels before submitting again.
Rendering and presenting clients coordinate writes until release; control
records remain private even when a client misbehaves.

One reserved completion slot per admitted surface holds its exact release token
until collected. Busy requires waiting for credit or acquiring another surface.
Stale requires fresh enrollment; denied and invalid are definitive refusals.
Exhaustion retires the identity; allocation failure unwinds its charge. Peer
loss discards undeliverable completions after retirement. Batch notifications
on readiness transitions, with arm/recheck before parking. Schedule runnable
lanes round-robin with item and time budgets independent of capacity. Drain
device completions regardless of client progress. A stalled lane cannot block
another lane's publication or force an allocation during retirement.

## Connecting a display to a renderer

Query the active mode before selecting a renderer. A display provider can
advertise `TU_DISPLAY_RENDER_IMPORT` and still accept only a subset of the
renderer’s layouts.

| Output metadata | Meaning |
| --- | --- |
| `provider`, `revision`, `output` | The display incarnation and the exact inventory and connector to which the lease applies. |
| `render_provider` | The renderer accepted by this output. Use that exact incarnation for EGL. A display-only device reports zero. |
| `import_layouts` | Immutable snapshot layouts the output accepts. Intersect with the renderer's supported exports for each output, including after hotplug. |

An older GPU session without metadata uses the original local packed BGRA8
contract. Software output remains independent of render discovery.
See [render providers and image exchange](render-contract.md) for rights,
lifetimes and negotiation, and [VirGL](virgl.md) for the virtio backend.

## Accelerated output lease

A holder of output authority can open `TU_DISPLAY_GPU_SESSION` on the
private display listener. This is exclusive with the terminal's pixel
presentation session for that connector. The application exports a sampling
leaf and an optional exact content point. A compositor or supervisor holding
the output can transfer them to the driver. Application render connections
carry no display authority.

| Transition | Virtio driver behavior |
| --- | --- |
| New source | Attach the source to the private composition context after checking its provider and usage. Hold its leaf while attached. |
| Present | Blit a mutable source into a nonvisible front. Select an immutable EGL snapshot directly. After a fenced select and flush, an active snapshot remains pinned until the following replacement or lease retirement. |
| Resize | Allocate and fill a new front before selection. Keep the old dimensions and front on a definite refusal. |
| End lease | Disable the output, detach sources, retire both fronts and release the connector reservation. A later owner presents its own content. |
| Lose driver | Report EOF to the holder. Device retirement handles outstanding command and scanout references before rebinding. |

On VirGL, EGL export initializes a private destination with one full GPU blit. The
driver waits for completion before publishing the immutable sampling leaf.
Scanout uses that texture directly. The mutable path copies into one of two
reusable mode-sized fronts. The snapshot path retains the active leaf and a
prepared replacement. Status acknowledges completed GPU and device commands,
with vblank timing outside the lease contract.
The Wayland compositor uses the same output lease when presenting EGL windows.

### Native desktop frame retirement

The native desktop composes and flushes on its Wayland thread. A presentation
worker exports and submits the completed EGL image or sends staged damage for
the pixel lease. The Wayland thread can receive input and dispatch clients
while the worker waits for the driver. A private completion descriptor brings
the result back to the Wayland loop, which owns frame callbacks and pacing.

| Transition | Compositor behavior |
| --- | --- |
| Frame submitted | Retain the exact buffer and lease. Further damage accumulates while the one shared composition target is in flight. |
| Present retired | Release the buffer reference and arm the next frame. Driver retirement is distinct from measured vblank. |
| VT suspend or output replacement | Detach seat input and disable scheduling. Acknowledge the park request after pending work has retired and the previous backing has been released. Resume repaints for the new lease and geometry. |
| Driver or compositor loss | Stop presentation on failure. Keep the image and lease until the worker returns. Kernel device retirement retains DMA backing until its existing quiescence checks pass. |

The current VirtIO transport uses the control queue. The wlroots desktop
composes cursors in software. A future cursor queue can update position without
primary-surface rendering, provided it has its own completion and cursor-image
lifetime and respects foreground output admission.

## Software compositor enrollment

Signed init can install a display lookup descriptor into a live child after
the child has execed its session image. The descriptor is close-on-exec, bound
to that process incarnation and image, and scoped to the selected driver's
`display` endpoint. A fork child cannot use the inherited lookup. Existing
connections close when the admitted image retires.

The compositor opens an advertised connector through the normal software
presentation handshake. Driver admission grants only the exact pixel mapping
and presentation lane. The driver retains exclusive output arbitration and
modesetting authority. The compositor writes its final XRGB8888 image directly
into the mapped surface. The driver performs the device upload, with reuse
after its completion. PID 1 does not relay pixel data.

The boot fixture holds the output before terminal launch, then waits for
compositor retirement and opens the regular text VT. For a logged-in session, display-srv redeems the compositor invitation, parks the text VT and restores text at logout. See [local graphical sessions](graphics-render-plan.md#starting-and-ending-a-local-session).

## Negotiating the output at enrollment

The first packet describes a provider and its connectors. During bootstrap,
init chooses a usable text output. With `TU_DISPLAY_POLICY_SELECT`, signed
display-srv can inspect delegated candidates and rebind the terminal to a
connected output. The terminal checks its font and grid before accepting.
A provider restart requires a fresh selection.

The text VT remains bound to its selected output. A desktop may open additional
outputs on the selected provider only when display policy delegated the group.
Older drivers keep their single-output handoff. Query metadata during setup
and on inventory changes, outside the ordinary presentation path.

| Wire value | Meaning |
| --- | --- |
| Provider and revision | Identify the inventory snapshot. A checked open compares the revision, output identity, timing and dimensions while claiming the output. A changed snapshot returns `ESTALE`. |
| Connector and mode ordinals | Enumerate records within that snapshot. Applications keep opaque output and timing identities for checked operations. |
| Refresh and physical dimensions | Zero denotes unknown. Virtio reports the active pixel size and base-block EDID dimensions when both physical axes are present. A compositor may pace repaint with its own timer. |
| Software layout | Version 1 grants packed XRGB8888. A pitched session supplies byte stride. A linear session also names the fourcc and pixel offset within the mapping. Both terminal and libc validate that the padded rows fit before the command page. |
| Render-import support | The output advertises its accepted render incarnation and allocation layouts. EGL connects to that exact renderer. Virtio currently accepts immutable packed BGRA8 images from its own incarnation. The Wayland client receives that route during setup. |

Software renderers may call `tunix_display_submit` and later
`tunix_display_reclaim` with its ticket. The compositor can handle client
events between those calls. Every alias to the submitted surface must remain
unmodified until reclaim succeeds. A second submit returns `EBUSY`, and a
ticket from a different submission returns `ESTALE`. The synchronous
`tunix_display_present` wrapper performs both operations. On the current
virtio path, release confirms that the device finished reading the source.
Scanout presentation time is a separate measurement.

### Connecting and disconnecting monitors

| Stage | Contract |
| --- | --- |
| Discover | `tunix_display_snapshot` returns a caller-owned copy. Match provider and opaque output identity. Connector numbers can change between snapshots. |
| Enroll | Open the selected `TU_DISPLAY_SEAT_OUTPUT` first. A `TU_DISPLAY_SEAT_MEMBER` indication allows a checked request from that same admitted image. Each lease still needs its own successful open. |
| Subscribe | If the primary advertises `TU_DISPLAY_REPORTS_CHANGES`, call `tunix_display_watch_outputs`. A separate nonblocking descriptor supplies a first notification even when the revision appears unchanged. |
| Reconcile | Read a notice. Validate the entire referenced snapshot before changing leases. Keep unaffected outputs alive, stop submitting changed sources and wait for retirement before replacing them. Echo the exact notice to acknowledge it. |
| Coalesce | The driver holds the revision until the reply and combines additional changes behind it. On malformed replies or connection loss, abandon that subscription. VT resume starts a new one. |
| Detach | `TU_DISPLAY_DETACHED` excludes a withdrawn virtual viewer from the desktop. A provider can retain a drawable fallback for text. The slot's PTY can survive without a monitor lease. |
| Blank | `TU_DISPLAY_RETIRE_BLANKS` means retiring the front stops scanout. A compositor can release graphics while retaining the input needed for wake. Other providers need a black frame. |

The virtio GPU shares a vector for queue completions and connector changes.
While a queue owner waits on its interrupt descriptor, it handles both
causes. Otherwise the operating descriptor wakes the idle dispatcher.
Both paths recheck the pending level under the queue mutex. The kernel
reads and acknowledges protected configuration bits during rearm.
The driver coalesces any change into a single notification for the dispatcher,
which queries display information and publishes the new inventory revision.
The [session compositor](tvvt-session.md) handles migration, scaling and layout.

### Multiple writable sources on one output

| Operation | Ownership and synchronization |
| --- | --- |
| Open | A supporting provider advertises `TU_DISPLAY_POOL_AVAILABLE`. The existing checked open binds the session to one output, timing and inventory revision. Enrollment exchanges two directional event pages. |
| Grow | The allocator requests another source when all reusable ones are busy. Each offer has a process-bound pixel grant, byte pitch, pixel offset, command range and independent release event. Allocation failure consumes no index. |
| Submit | Publish damage and the selected source on the shared lane. One command can await acceptance at a time. No per-frame FD transfer is needed. |
| Accept | The provider has consumed the command. The compositor can schedule another frame using a different writable source. |
| Reuse | The source's own release sequence must match its last submission. A copying provider can release after upload. A provider still scanning the source holds it through a confirmed switch or disable. |
| Close | The driver fences scanout retirement and withdraws grants before acknowledging orderly close. Device uncertainty retains backing for reset. |

The native Pixman compositor uses wlroots buffer locks for busy sources and
accumulates damage separately for each backing. The text console on a pool-only
provider compares its retained cells with the selected source’s own cell cache.
For callers requiring one permanent drawing address, libc supplies a private
staging image on a pool-only provider. This compatibility path copies damage
into an available source and refreshes its full contents when switching sources.

`displayctl modes` walks the selected physical VT's timings under one
inventory revision. `displayctl set-mode INDEX` queries that record and
submits its identity for an administrative modeset. Existing scripts can
still request custom dimensions with `displayctl set WIDTHxHEIGHT`.

The [driver SDK](tpkg.md) fingerprints display, render and the optional
VirGL protocol separately. Revision 7 virtio packages retain their original
combined fingerprint. See [render interfaces](render-contract.md) for new
drivers.

The driver SDK ships the same provider-local `Output`, `Lease`, and `Surface`
state machines used by the virtio driver in `<tunix/driver/display_state.hpp>`.
The SDK also publishes checked damage snapshots and stride-aware staging in
`<tunix/driver/display_pixels.hpp>`. Direct backends can use `ScanoutReader`
to release the displaced surface on a confirmed hardware switch.
Serialize calls per output. Keep each lease at a stable address while surfaces
refer to it. Submit records the source content generation and returns a token.
Only the backend observing the corresponding release fence may retire it.
A modeset transfers the displaced backing to the backend for retirement.
These C++ helpers keep private state inside the driver process.

When the physical driver exits, init first attempts a fresh incarnation for
that device. After a repeated exit it can nominate another enrolled GPU.
Terminal-srv reserves replacement cell grids for all physical VTs and repaints
the selected one before notifying foreground applications of the new size.
