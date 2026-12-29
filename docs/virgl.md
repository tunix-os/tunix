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

The server admits one request per ready connection per poll round and
reserves space for a reply. A slow reader cannot block another connection.
The command page bounds each submit. A lane can hold many batches and grow
within the memory budget.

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
| `COMMAND` | Copy once into private DMA storage, check the packet structure and replace resource operands with provider-owned names. Account state and shader fragments before publication. No client-supplied DMA addresses, attachment, blob-management or video commands pass through. |
| `EXPORT`, `IMPORT` | Export produces a fenced, immutable color snapshot. Another context may sample the leaf. It cannot write it or gain presentation rights. |
| `STORAGE` | Persistent coherent buffer with page-rounded, initialized host storage. Requires both a negotiated host-visible window and renderer support. No raw BAR offset or device handle crosses the application interface. |

**Fence semantics** depend on enrollment. Ordinary command replies wait for
retirement. `STREAM` reserves the last cache line of the shared lane for a
timeline before the first submit. A successful command reply then means
queued. Read the completed sequence with acquire ordering, or submit
`WAIT` for an earlier command on the same connection. `UINT64_MAX` indicates
loss. Only the driver's private ledger authorizes retirement and storage reuse.

The queue depth determines the number of in-flight submissions. Completions
can arrive out of order. Each completed descriptor becomes reusable immediately,
while the command bytes and timelines advance in submission order. Synchronous
resource transitions drain earlier submissions before taking over staging.

**Pixel transfers** can use a per-connection DMA window. Mesa starts with
the ordinary command lane. A large transfer can fund a window immediately.
On providers offering queued uploads, repeated smaller texture writes also
qualify once their total fills a lane. At that point tightly packed updates
can use the same rotating slots as large uploads. If allocation fails, Mesa
keeps using the ordinary lane and retries growth on increased demand.

| Request | When the CPU can reuse the bytes |
| --- | --- |
| Direct read | The driver queues the read after the draw on the same context and waits through the read's fence before replying. This covers both the draw and the DMA without a separate round trip for the draw. |
| Direct write | The device has consumed the source on successful reply. |
| Queued upload | Wait for the corresponding timeline sequence. Mesa alternates slots so it can fill one while the device consumes the other. |

Large, aligned writes into these DMA pages use AVX2 streaming stores
followed by a store fence before publication. Small writes and row copies
use libc.

When a client uses both directions for large transfers, Mesa requests room
for a separate readback range. The driver can keep an upload texture and a
readback target attached at the same time. It validates every box against
the full grant, then translates its byte offset into the resource's own
attachment. If the requested ranges overlap, it fences and detaches the
conflicting translation first. Clients with smaller grants can still tile
or reuse the whole window in either direction.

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
