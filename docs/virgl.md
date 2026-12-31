# VirGL on virtio-gpu {#virgl_transport}

The userspace virtio GPU driver implements the
[render provider contract](render-contract.md). Its extended protocol is
`TU_VIRGL_PROTOCOL` revision 3 in `<tunix/virgl.h>`. Capsets, resource names,
commands and fence rules belong to this backend. A device with only the
2D virtio feature set still provides a [display](display-contract.md).

## Storage and DMA

The driver queries `TUNIX_DEVICE_GPU_INFO` after activation. For this
device, `mapping[1]` gives the number of negotiated capsets. Read each
version and payload size from the device.

| Request on the operating FD | Ownership and lifetime |
| --- | --- |
| `TU_RENDER_PRIVATE` | Request free page-aligned IOVA space beyond the bootstrap arena with `peer=-1`. The driver owns the CPU mapping. The device can read and write the new pages. |
| `TU_RENDER_RELEASE_PRIVATE` | Supply the offset after the final fence. Release revokes the CPU mapping and waits for IOMMU invalidation before reclaiming pages. Unknown completion requires whole-grant retirement. |
| `TU_RENDER_WINDOW_TRANSFER` | Supply one authenticated render peer. The driver lends fresh, zeroed, bidirectional DMA memory for pixels. Fence the last transfer and detach backing before `TU_RENDER_RELEASE_TRANSFER`. |
| `TU_RENDER_WINDOW_OFFER_*` | Lend a mapped region of the discovered host-visible BAR with the negotiated cache policy. Withdraw CPU access before device unmap. |
| `TU_DISPLAY_OFFER` | Lend eligible display pixels to a presentation peer. This excludes private staging and render transfers. |

The first four operations use `TU_RENDER_WINDOW_IOCTL`. The original
display-private DMA requests remain available to older drivers with the
same render DMA grant.

The driver accounts private VirGL textures, buffers and state objects through
one growable reservation. `TU_RENDER_RESIZE_RESERVATION` sets its byte charge
while the reservation and its provider incarnation are live. It takes a
positive byte count and leaves the charge intact on refusal. Registry ownership
serializes growth, and bytes become reusable after confirmed hardware retirement.
Transferable allocations still carry individual lifetime references.

## Common 2D profile

| Operation | Application contract |
| --- | --- |
| Create | Request a single-level packed BGRA8 texture and its usage rights. Completion returns a local name and an allocation FD. The driver clears the texture before returning either. Dimensions must fit the renderer's advertised 2D limit. |
| Export and bind | Derive a subset of the leaf's sample and target rights using `TU_RENDER_DERIVE`. The new FD inherits the calling descriptor's outer rights ceiling, including any removal of transfer permission. Pass an eligible FD with SCM_RIGHTS. Binding it creates a name in the receiving context. Imported handles cannot grant modesetting, MMIO or access to other allocations. |
| Clear and blit | Clears require target access. Blits require a sample source, a distinct writable destination and valid rectangles. Each successful write has a content identity consisting of the writer context and request sequence. Send that pair alongside the allocation when a consumer needs an exact version. A blit with a stale acquire point fails before submission. |
| Open a lane | `TU_RENDER_LANE` takes a page-aligned byte size. Its reply carries an FD for ordinary shared RAM and the maximum blits per hardware submission in `name`. The client can map the window read/write. Its descriptor cannot resize it. |
| Submit a batch | Write packed `tunix_render_blit` records at the chosen offset and send one process-bound `TU_RENDER_SUBMIT` request for the slice. Keep the slice stable until completion. The driver snapshots and translates each record once, validates the whole batch and issues one fenced hardware submission. Queued requests can use separate slices of the same window. |
| Transfer pixels | `UPLOAD` requires target rights and `DOWNLOAD` requires sample rights. Each request moves a packed BGRA8 rectangle between a validated window slice and the texture through the driver's private 4-KiB transfer page. Tile larger transfers. GPU-to-GPU blits keep pixels on the device. |
| Complete and release | A successful reply names the exact retired request sequence. A completion covers rendering or transfer, independent of display timing. Dropping a local name releases its device attachment. A leaf in another process or an in-flight descriptor message keeps the allocation alive. |
| Fork, exec and loss | An inherited socket cannot issue render requests. Image retirement closes its provider connection even when another process retains the FD. Shared bytes alone cannot submit work. A replacement driver rejects old leaves with `ESTALE`. Connection loss before a reply leaves that request's outcome unknown. |

The server handles one control packet or a bounded number of queued
requests per ready connection per turn. It reserves room for each result
before accepting work. A slow reader cannot block another connection.
The command page bounds each submit. A lane can hold many batches within
the memory budget.

## Mesa transport

The driver requires a VirGL v2 capset with BGRA8 sampling, rendering,
a nonzero 2D texture limit and clear-texture support. The typed operations
above remain available independently of the extended Mesa path. Query
`TU_RENDER_VIRGL_FEATURES` for transport features and `TU_RENDER_VIRGL_CAPS`
for GPU limits. Mesa intersects the two before advertising extensions.

| Operation | What the driver checks |
| --- | --- |
| `IMAGE` | Target, format, binds, dimensions, mip chain, layer count and samples. Charge and initialize every subresource, including faces and compressed edge blocks. |
| `READ_BOX`, `WRITE_BOX` | One mip slice per request. Validate coordinates in texels, byte stride and the final byte of the last block row. Resolve multisampled images before transfer. |
| `TRANSFER_LANE`, `READ_DIRECT`, `WRITE_DIRECT` | An opted-in stream can borrow a larger CPU/DMA window. The driver supplies the backing and translates a validated box into one transfer. Hold the data stable until completion. Under memory pressure Mesa can split transfers into smaller tiles. |
| `QUEUE_UPLOAD` | Transfer from an opted-in stream's pixel window. Keep the source range unchanged until its timeline sequence retires. |
| `COPY_LANE` | Attach a page-aligned prefix of the pixel window to a driver-owned staging resource. Reserve any suffix for readback. Requires `TU_VIRGL_BATCH_UPLOAD`. |
| `SUBMIT` | Validate upload boxes, commands and an optional final snapshot together. The driver encodes the transfers and blit. One fence covers the entire submission. |
| `PRESENT` | Submit a batch with a mandatory snapshot to a [presentation slot](render-contract.md#persistent-presentation-slots). Use allocation zero to register and receive the FD, then the returned ID for reuse. `EBUSY` means the consumer has yet to release the previous point. |
| `COMMAND` | Copy once into private DMA storage, check the packet structure and replace resource operands with provider-owned names. Account state and shader fragments before publication. No client-supplied DMA addresses, attachment, blob-management or video commands pass through. |
| `EXPORT`, `IMPORT` | Export produces a fenced, immutable color snapshot. Another context may sample the leaf. It cannot write it or gain presentation rights. |
| `STORAGE` | Persistent coherent buffer with page-rounded, initialized host storage. Requires both a negotiated host-visible window and renderer support. No raw BAR offset or device handle crosses the application interface. |

### Completion and waiting

Ordinary command replies wait for retirement.
`STREAM` reserves the last cache line of the shared lane for a
timeline before the first submit. A successful command reply then means
queued. Read the completed sequence with acquire ordering, or submit
`WAIT` for an earlier command on the same connection. `UINT64_MAX` indicates
loss. Only the driver's private ledger authorizes retirement and storage reuse.

With [submission queues](render-contract.md#submission-and-completion-queues),
the driver accepts 2D clears, blits and blit batches, plus these Mesa operations.

| Queued request | Constraint |
| --- | --- |
| `COMMAND`, `QUEUE_UPLOAD` | Keep the referenced bytes stable as specified above. |
| `SUBMIT` | No snapshot. An exported snapshot requires an FD in the response. |
| `PRESENT` | Reuse an existing slot. Register the first allocation on the socket. |

Mesa can issue consecutive `COMMAND` requests into disjoint ranges of
the lane. Each request is published immediately. When the queue fills
but the lane still has space, Mesa reaps one admission result and keeps
submitting. It drains outstanding results before reusing the lane,
switching to control or waiting for pending work. A rejected queued
command stops the stream because later commands may depend on its result.

First registrations and FD transfers stay on the socket. A swap waits for
admission before publishing its point on Wayland. It need not wait for GPU
retirement. Set `TUNIX_RENDER_QUEUE=0` before opening the context to compare
packet submission with the same graphics workload.

Device descriptor capacity limits in-flight hardware work. Completions
can arrive out of order. Each completed descriptor becomes reusable immediately,
while the command bytes and timelines advance in submission order. Synchronous
resource transitions drain earlier submissions before taking over staging.

The driver tracks live staging ranges by byte offset. A request owns its
command and response range through completion. An overlapping request fails
before publication. The lookup cost follows the number of live ranges.

Changing a texture's context membership requires a control-queue
acknowledgement. The driver drains earlier GPU uses before detaching it.
It can notify the device once for a detach and attach in distinct contexts,
then check both replies before publishing the new name. Releasing a host-only
texture with no guest backing also needs only an acknowledgement after that
drain. None of these replies advances a client timeline.

For texture creation and short resource acknowledgements, the driver can
[monitor](pthread-runtime.md) the used index in coherent queue memory
before parking. The bounded wait budget covers the entire batch. On a
miss the driver arms interrupts and checks the index again. Only a valid
reply retires a descriptor.

With `TU_VIRGL_TIMELINE_EVENT`, a client can block on its own stream
without making the provider wait inside dispatch. One waiter publishes
`wake_at`, checks `completed` again and waits on that word together with
the connection. Recheck after every wake. Driver loss invalidates the
stream. Mesa can fall back to `WAIT` to engage the device watchdog.

An isolated submission uses ordinary completion interrupts. When asynchronous
snapshots arrive less than 125 µs apart, the driver can suppress notifications
and harvest completed descriptors on the next submit. Each scan with work
outstanding also schedules a final check at the end of that interval. This
check rearms interrupts and rechecks the used ring before sleeping. An idle
queue needs no timer. Only device replies advance the timeline.

For concurrent submissions the driver can combine doorbells within a
dispatch pass. It flushes before a blocking device operation and before
the next event wait. It never delays an isolated job to form a batch.
The QEMU VirGL profile enables `ioeventfd` for queue notifications.
Set `QEMU_GPU_IOEVENTFD=0` to compare the emulated MMIO path.

### Window snapshots

An asynchronous export requires [deferred acquire](render-contract.md#immutable-color-exchange)
at both ends. A driver-private receipt follows the snapshot even if its
producer exits. First use waits for the blit and fails if it or any earlier
command on the stream failed.

The driver appends one device-local blit to the producer's command stream.
The client can still draw through bindings to its original texture after
the swap. Exporting that texture directly would let subsequent writes change
a frame being sampled or scanned out. A slot reuses the registration and
eligible storage without exposing a writable texture to the consumer.

An exact match between the source texture and the negotiated private image
avoids a channel conversion during the blit. Mesa requests this only for a
format supported by the producer, bridge and consumer. Legacy and sRGB
paths retain the BGRA conversion. A format change requires a matching slot.

| Situation | Driver action |
| --- | --- |
| Replacing an unacquired frame | The same stream can order another write to the still-private backing. Its receipt covers all earlier writes and completes only at the newest point. An earlier failure remains visible. |
| First acquire | Detach the backing from the slot and issue the immutable leaf for the current point. Further writes cannot modify that leaf. |
| Released without sampling | Keep the charged texture on its producing resource. Only a retired write and the last leaf's disappearance permit reissue. |
| Prior write still pending | With `TU_VIRGL_YIELD_REUSE`, the driver can refuse before publication. On `EAGAIN` with a nonzero `name`, wait for `request.sequence - name` and submit with a fresh sequence. |
| Binding for sampling | Remove the texture from reuse. GPU sampler views can outlive an imported name. |
| Binding after skipped frames | If the slot is still empty, the driver can prepare one replacement in the producer's empty format pool while earlier draws are already drained. This uses a separate, charged allocation. Failure leaves the ordinary on-demand path available. |
| Direct scanout | Hold a leaf through the fenced replacement or output disable. The texture can return to the producer after the last leaf closes. |
| Release, pressure or producer teardown | Reclaim cold storage in return order. Drop spare textures on pressure or teardown. Active leaves keep their backing. |

### Pixel transfers

Mesa starts with the ordinary command lane. A large transfer can fund a
window immediately.
On providers offering queued uploads, repeated smaller texture writes also
qualify once their total fills a lane. Mesa reserves only the bytes needed
by each transfer, including alignment and wrap padding. Growth follows
burst demand. On allocation failure it can tile through a smaller window
or the ordinary lane.

| Request | When the CPU can reuse the bytes |
| --- | --- |
| Direct read | The driver queues the read after the draw on the same context and waits through the read's fence before replying. This covers both the draw and the DMA without a separate round trip for the draw. |
| Direct write | The device has consumed the source on successful reply. |
| Queued upload or batch | A range stays live through the corresponding timeline sequence. Wait only when a new reservation would overwrite an outstanding range. |

Mesa can reorder four 8-bit channels per pixel with AVX2 during format
conversion. For large, aligned DMA uploads, it streams tightly packed
pixels or complete vectors from padded rows and fences once per tile.
The transfer excludes row padding. Small or unaligned copies use libc.

For batched writes, the driver checks each destination and staging range.
Only the driver can encode `COPY_TRANSFER3D`. The host orders it against
previous draws. CPU-only shadows can be filled while those draws run.
Reads and device-visible mappings retain their synchronization.

Without staging support, the driver maps just the pages touched after
a resource switch. It can widen the attachment on repeated use. Conflicting
translations are fenced and detached before the range changes owners.

For a large, tightly packed, read-only texture map, Gallium can borrow a
completed slice until unmap. This avoids copying it through the texture's
CPU shadow. While the borrowed data is live the window cannot move or be
reused. Other contexts can still submit commands and transfer through the
ordinary lane. Padded, multi-slice and writable maps keep the copy path.

When the allocator finds a free 2 MiB span, it also checks the immediate
neighbors on either side. A single physical run can let the host renderer
transfer pixels without a temporary copy. Each lookup holds one allocator
shard. A hole ends the search in that direction. The driver can use smaller
runs or single pages without compaction. The device sees one contiguous
I/O address range either way.

Moving a resource to copied I/O or dropping it retires its attachment.
Withdrawal or resize drains both directions before any pages are released.
Query buffers detach immediately because the renderer can use their backing
for later results.

**Persistent storage** consumes space in the device aperture and the client's
mapping budget. Mesa can retry its own temporary uploads with a staging
buffer and an explicit flush. An application requesting persistent or coherent
storage must receive the requested semantics or an allocation error. A draw
that cannot upload its current vertex attributes reports `GL_OUT_OF_MEMORY`
and retries validation on the next draw.

**Mapping lifetime** follows the process incarnation, executable image and
provider. Only that image can attach an offer. Fork inherits inert mappings.
Normal detach discards a drained mapping. Forced withdrawal replaces live
aliases with discard pages and waits for TLB acknowledgments. Unknown device
completion requires whole-grant retirement. Clients must reopen after loss.

After a reset, QEMU can still be retiring the previous driver's host mappings
when the new driver's first display query arrives. While waiting for that
query, the driver can ring the doorbell again with exponential backoff.
It publishes one descriptor chain and keeps its original deadline. Normal
submission and presentation use the ordinary interrupt path.

**Graphics reset notification** is available to EGL contexts created with
`EGL_LOSE_CONTEXT_ON_RESET`. A failed submission, a lost connection or a
failed GPU completion invalidates the contexts sharing that connection.
Mesa checks local state and the completion word when the application calls
`glGetGraphicsResetStatus`. A disconnect can first become visible on the
next exchange. `GL_UNKNOWN_CONTEXT_RESET` conveys that Mesa cannot attribute
the failure to a particular client. Discard the old objects, reopen EGL and
rebuild application state. Never replay a submission with an unknown result.

See [VirGL qualification](graphics-render-plan.md#virgl-qualification)
for virtual IOMMUs, conformance, device loss and performance tests.
