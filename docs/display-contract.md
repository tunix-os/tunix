# Native display contract v1

This is the backend-neutral G1 contract for the G2 driver and G3 console.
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
[guest qualification](display-driver-plan.md#virtio-gpu-qualification).

## Enrollment and owner ordering

Signed init authorizes the physical console at launch and explicitly delegates each replacement GPU incarnation. Multi-client display-srv policy is a future extension. The kernel attests the process, executable image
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

After submission, revoking a lease or unplugging the output closes admission.
Keep the candidate and last confirmed backing in the device ledger. Only the
matching backend confirmation publishes the new active state. Preserve the
displaced backing independently until its release fence. A definitive
non-activation and drain discards the candidate. An uncertain result keeps
the transaction submitted and blocks another modeset until readback or proven
quiescence. Reject late and duplicate completions. A successful late activation
after disconnect updates physical ownership without reopening admission.
The final owner may destroy its records only after device retirement; user
driver process destruction cannot itself release kernel DMA backing.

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
