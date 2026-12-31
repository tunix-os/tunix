# Render providers and image exchange {#render_contract}

An application can render offscreen without a monitor lease. A terminal
can use a display without a renderer. A compositor joins the two only
when the output accepts the renderer's images.

| Owner | Responsibility |
| --- | --- |
| Kernel | Admit the device grant, authenticate peers, account allocations, scope mappings and revoke access. |
| Userspace driver | Own contexts, commands, object names, backing storage and hardware completion. Publish the protocols the device can support. |
| Mesa | Match a live provider to a compiled backend, compile shaders and translate Gallium operations through that backend. |
| Compositor | Negotiate image exchange, import snapshots, compose and present under the [output lease](display-contract.md). |
| Application | Use EGL or a supported native protocol. Keep the control stream serialized per context. Rebuild objects after loss. |

## Selecting a renderer

Include `<tunix/render_selection.h>`. Call `tunix_render_connect(exact, after, &info)`
in thread context. Setup may block. The returned socket is nonblocking and
close-on-exec. The connection identifies a single provider incarnation and
a context scoped to that provider. Both IDs are opaque 64-bit values.

| Intent | Arguments | Behavior |
| --- | --- | --- |
| Discover | Both zero | Start with the oldest available render provider. |
| Continue | Zero, then the last provider returned | Walk forward in incarnation order. Skip endpoints lacking identification. `ENODEV` ends the walk. |
| Match an output | Its nonzero `render_provider`, then zero | Open only that incarnation. A replacement requires fresh output feedback. |

The kernel records its selection in `TUNIX_SO_RENDER_PROVIDER`. The client checks
the opening record and the versioned `TU_RENDER_IDENTIFY` result against it.
New clients spend request 1 on identification, then start their own operations
at 2. Original clients can still start at 1 on compatible backends.

Three different versions matter when adding a renderer.

| Version | Compared by | Determines |
| --- | --- | --- |
| Driver SDK interface revision | Driver admission | Which kernel and SDK interfaces this executable was built against. |
| Provider description version and size | Client connection helper | How to decode the common record. Unknown optional flag bits can be ignored. |
| Protocol tag and exact revision | Mesa backend or native client | Which command language to speak on this connection. |

A matching protocol is necessary but insufficient. Match required capabilities
as well. A context can support shared commands without DMA, or image exchange
without either. The display's `import_layouts` and the renderer's `exports`
must intersect for presentation. A published flag grants no mapping rights.

## Command and completion rules

Use `tunix_render_exchange` for synchronous control messages. Supply one borrowed
input FD or `-1`, and an output pointer only when success returns an owned FD.
A successful exchange still requires checking `reply.error`. If the exchange
itself fails, close the connection. The operation may already have taken effect.

| Mechanism | Contract |
| --- | --- |
| Shared lane | Allocate only when supported. Keep a submitted slice stable until its corresponding completion. The driver validates a private command snapshot. |
| Blits | Check `TU_RENDER_BLITS` before using the common 2D operations. The [VirGL backend](virgl.md) implements this optional profile. |
| Timeline | An opted-in provider can acknowledge queueing before retirement. A release-published completion word permits acquire polling. `UINT64_MAX` signals loss. Only private provider state can authorize reuse. |
| Content point | A context and sequence identify one version of a resource within its provider. A point never grants access to the resource. |
| Disconnect | Stop issuing work. Never infer device completion from a timeout, a dead process or a writable shared word. Reconnect and recreate after provider loss. |

### Submission and completion queues

When `info.flags` includes `TU_RENDER_QUEUES`, a context can keep its
existing socket for control and use shared rings for FD-free operations.
Include `<tunix/render_queue.h>`. The backend specifies eligible operations.
Serialize both paths with the same context lock and sequence counter.

| Client action | Ordering and errors |
| --- | --- |
| Open | With no outstanding requests, call `tunix_render_queue_open` with the connected FD and last issued sequence. A positive result enables the queue. Zero permits packet control with the updated sequence. A negative result requires closing the connection. |
| Submit | Assign consecutive sequences and call `tunix_render_queue_submit` with one or more request records. The call reserves one completion per request. `EAGAIN` publishes nothing. Reap earlier results or split a batch larger than the capacity. |
| Reap | `tunix_render_queue_receive` returns the oldest admission result. Check its `error`. A nonblocking call returns `EAGAIN` if the response is pending. A blocking call can briefly use a hardware wait before parking on the socket. |
| Reuse | An admission response releases the copied command bytes. Referenced resources and pixel ranges still follow the backend's GPU retirement rules. |
| Control or resize | Consume all responses before another packet, including any FD exchange. To change capacity, close the drained queue and reopen on the same context with a new minimum. Zero requests the smallest page-backed pair. |
| Loss | Either direction of socket shutdown stops both queues. Closing the enrolled FD withdraws the associated mappings, even if a duplicate survives. Discard the context on transport failure. Never replay an operation whose result is unknown. |

The kernel binds each end to its process image, descriptor and provider
connection. The caller funds the rings against IPC memory budgets. Only the
owner can write each direction. A fork inherits inert mappings. Shared
address spaces and shared descriptor tables use packet control.

Ordinary publication and acknowledgement use shared memory. When a reader
arms its cursor it rechecks the tail before sleeping. The first publication
on an empty queue kicks the matching poll source if the reader is armed.
Further appends share that notification while the queue remains readable.
The driver checks credit and sequence against private counters, copies each
descriptor and validates its referenced bytes before use. The kernel handles
enrollment, revocation and poll readiness without interpreting GPU commands.

## Images, layouts and rights

An allocation FD names a *leaf* carrying a subset of the allocation's rights.
Use `TU_RENDER_DERIVE` to narrow sample or target permission and `SCM_RIGHTS`
to send the leaf. The outer FD rights still govern transfer. Deriving sample
access alone cannot turn mutable storage into an immutable snapshot.

The v2 descriptor in `<tunix/render_image.h>` contains a header followed by
one record per plane. The total charged size includes gaps and padding.
Each plane specifies offset, row stride and extent in bytes. The kernel checks
sample alignment, extent arithmetic, row capacity and non-overlap.

| Operation | Descriptor | Result |
| --- | --- | --- |
| `TU_RENDER_CREATE_IMAGE` | Operating grant | Supply the complete layout with zero identity fields. Success creates a leaf with kernel-assigned provider, grant and allocation IDs. |
| `TU_RENDER_DESCRIBE_IMAGE` | Leaf | Initialize version and byte capacity. A header-sized buffer returns the required size on `ENOSPC`. A description survives provider loss. |
| `TU_RENDER_IMPORT_IMAGE` | Operating grant | Prefix the output buffer with a source FD record. Its size is excluded from the image size. A leaf from a different grant is stale. |
| `TU_RENDER_WATCH` | Leaf, issuing driver only | Poll the returned FD for the last leaf to disappear. Also retire outstanding device references before reclaiming backing. |
| `TU_RENDER_REISSUE_IMAGE` | Operating grant | Reuse the reservation and sole watch of a retired queued snapshot. Return a fresh sample-only leaf with a new allocation ID and a later point on the same timeline. |

The descriptor supports ARGB, XRGB, ABGR and XBGR 8888, RGB565, NV12 and P010.
For two-plane formats the chroma dimensions round up. Linear planes describe
physical storage within the allocation. Private planes describe logical
transfers only. Neither form exposes a CPU address or an IOVA.

### Immutable color exchange

A producer exports a sample-only snapshot with its exact ready point.
The consumer validates the leaf, layout and provider even
when the sender negotiated a compatible mask. EGL, Wayland and
[Xwayland](xwayland.md#graphics-objects-and-lifetime) share these contracts.
Two imports of one immutable allocation can have independent lifetimes.
Releasing either view leaves the other usable. This does not grant write
access or change the ready point.

| Bit | Accepted layout |
| --- | --- |
| `TU_RENDER_BGRA8_V1` | Completed, provider-private, one tightly packed ARGB8888 plane with zero offset. The original allocation ABI can describe this shape. |
| `TU_RENDER_LINEAR_V2` | Completed, one linear 32-bit color plane, including pitched rows and channel order from the fourcc. |
| `TU_RENDER_BGRA8_ACQUIRE` | Same packed private layout, with a queued write. The provider must establish successful completion before any read, import for sampling or scanout. |
| `TU_RENDER_BGRX8_ACQUIRE`, `TU_RENDER_RGBA8_ACQUIRE`, `TU_RENDER_RGBX8_ACQUIRE` | Individually negotiated private XRGB8888, ABGR8888 and XBGR8888 images with the same acquire rule. Use the image description and import APIs for these formats. |

All participants must opt in to deferred acquire, including any bridge.
A recipient may describe, forward or discard a queued image immediately.
An explicit EGL snapshot export still returns a completed image.

For Wayland and scanout, row zero contains the top row, with pixels ordered
left to right. Alpha is premultiplied. Formats with an X channel are opaque.
A backend translates its native orientation at the exchange boundary. An
ordinary EGL texture export preserves the texture's own row order.

An image valid for accounting may still be unsuitable for presentation.
Cross-device import and vendor-specific tiling need explicit contracts.
An output with no compatible layout can still offer software presentation.

### Persistent presentation slots

A slot names a stream of frames with one producer, one consumer and fixed
geometry. It carries **no pixels**. An application that needs an independent
image should export an immutable snapshot.

The provider must advertise `TU_RENDER_PRESENT_SLOTS`. The Wayland v3
buffer manager can then advertise `TU_RENDER_COLOR_SLOT` together with
the deferred acquire bits for the layouts it accepts. Check both the slot
bit and the specific layout. The original spelling `TU_RENDER_BGRA8_SLOT`
names the same wire bit. Older peers keep using ordinary snapshots.

| Step | Owner and action |
| --- | --- |
| Register | The producer submits the first frame through the backend. Send the returned registration FD **once**. The kernel charges a control page and metadata separately from the backing image. |
| Claim | The consumer validates the registration via `tunix_render_slot_layout`, keeps the FD open and sends it with `TU_RENDER_CLAIM_SLOT`. Exactly one context can claim it. Only the consumer maps the returned shared status page. |
| Attach | Load `published` with acquire ordering. The provider privately records the allocation, producer, consumer and submission sequence. The page cannot authorize a different point. |
| Sample or scan out | Send `TU_RENDER_ACQUIRE_SLOT` with the allocation and sequence. The first successful acquire detaches an immutable leaf. Retain that leaf for subsequent uses. Device completion is still required before reading pixels. |
| Skip | A superseded frame needs no acquire, texture import or new image descriptor. |
| Release | After the final attachment retires, store its sequence to `released` with release ordering before sending `wl_buffer.release`. The producer can then reuse the registration. The provider separately checks hardware retirement before reusing storage. |
| Retire | Close the registration on resize, context change or teardown. A new consumer must claim a new registration. Detached images retain their ordinary lifetime. |

The SDK's `tunix::render::Presentation` implements registration, claim and
sequence checks. Both producer and consumer use `tunix_render_same_layout`
to check dimensions, format, modifier, plane offset, stride and byte extents.
A layout change needs a new registration. The backend owns device receipts
and backing retirement.

Use `TU_RENDER_DESCRIBE_IMAGE` for registrations. Legacy pixel import refuses
them, and a registration ID by itself grants no sampling rights.

### Reusing backing

1. Wait for the allocation watch to report hangup. A derived leaf, a
   descriptor in transit or a scanout pin can delay this indefinitely.
2. Disarm the watch. Retire all hardware uses and any bindings that could
   still access the old contents. Serialize all watch operations.
3. Reissue only with the original grant, retired ID and unchanged geometry.
   `EBUSY` leaves the storage charged and the watch unchanged. A stale ID
   fails with `ESTALE`. Use the output ID only after a successful return.
4. Rearm the watch for the new ID even if delivery of the leaf fails. To evict
   idle storage, retire the backing and close the watch.

### Dispatch and backpressure

The SDK uses a [persistent event set](ipc.md#persistent-event-sets) so the
cost of dispatch follows ready work. It falls back to polling the same
descriptors if it cannot register a subscription, including after submission.

| Source | Readiness rule |
| --- | --- |
| Control packet | Handle one packet per turn. While a reply is blocked, wait for room to send it before reading another request. |
| Submission queue | Give each ready context a bounded turn. A client that stops reading exhausts its own credits. More ready contexts stay in FIFO order. Recheck only active queues while making progress, returning for control, completion and admission work between turns. |
| Allocation | A one-shot hangup returns the watch to the backend. Reissue rearms it with the new allocation's slot. Closing the watch unregisters it. |
| New connection or lane | Charge before admission. A backend with reusable storage can implement `reclaim(error)` to free idle reservations before one allocation retry. |
| Listener under pressure | If accept runs out of descriptors or memory, temporarily stop watching the listener. Continue processing clients and releases until the admission retry deadline. |
| Timed progress | An optional backend `service_deadline()` services due work between batches and returns the next absolute monotonic deadline in nanoseconds. Return `UINT64_MAX` when idle. |
| Hardware notification | An optional `dispatch_batch(count)` receives the number of active contexts in a ready batch. Coalesce notifications only when the device supports it. Flush before waiting for a result or for more work. |

To opt in, advertise `TU_RENDER_QUEUES` and implement `queueable(request)`.
Only accept operations that need no FD or allocation watch. The SDK sets
`reply.queued` before calling `submit`. If rejection makes later requests
unsafe, set `reply.lost` to retire just this context. Queue depth, the
dispatch quantum and hardware descriptor capacity are independent.

## Adding a backend

1. **Admit the hardware.** In the device backend, discover the resources and
   prove ownership, interrupt isolation and retirement. Describe only the
   available allocation ledger, bidirectional DMA and mappable aperture in
   `RenderResources`. A display-only driver needs none of these. A retained
   boot display registers its own availability and claim operations.
2. **Declare the driver interfaces.** Use the [driver SDK](tpkg.md) launch
   and render interfaces. Add display only for scanout. Give private command
   types their own header and revision. Keep device limits, register offsets,
   reset sequences and command validation inside the backend.
3. **Serve the endpoint.** The SDK's `tunix::render::Channel` and
   `render_server.hpp` handle identification, message ownership, allocation
   watches and one pending reply per client. Implement open, submit, disconnect
   and retirement. Keep asynchronous state outside movable client slots. Charge
   private objects with `RenderBudget` through their final device use.
4. **Integrate the Mesa backend.** Register a `tunix_backend` with protocol,
   revision, required flags, supported layouts and a factory. The factory takes
   ownership of the already identified FD even on failure. Provide the Gallium
   screen and snapshot import and export hooks. Keep transport-specific choices
   out of EGL, Wayland and applications.
5. **Verify the boundary.** Test discovery, exact selection, incompatible
   layouts, padded rows, pressure, producer exit and replacement. Verify the
   actual rendered pixels. Check software presentation independently.

Unbound Mesa prefers device execution over a compatible CPU provider.
An output-bound screen must match the requested incarnation. The native
extensions in `<EGL/egltunix_render.h>` report the selected screen, export for a
consumer's mask and import a borrowed snapshot FD. Standalone software reports
a zero provider record.

| Check | What it distinguishes |
| --- | --- |
| `make -j32 test-render-portability` | Host checks for identification, descriptor ownership, allocation arithmetic, policy and device-resource boundaries. |
| `make -j32 test-render-provider` | A test-only driver exchanges sealed CPU images with a softpipe-only Mesa build. It has no display, GPU command stream, transfer DMA or aperture. A disposable PCI grant exercises real enrollment. |
| `make -j32 test-render-provider PORTS_FEATURES=mesa.devices=on` | Repeat with the shipping Mesa registry. The same protocol and image checks must pass without a hardware renderer. |
| `make -j32 test-mesa-egl` | Device execution, application EGL and output integration on [VirGL](graphics-render-plan.md#virgl-qualification). |
| `make -j32 test-mesa-egl MESA_TEST_VIRGL=0` | Standalone software without a render endpoint. |

See [display portability checks](display-portability-audit.md) for output
lifetimes and [EGL windows](graphics-render-plan.md#accelerated-egl-windows)
for compositor handoff.
