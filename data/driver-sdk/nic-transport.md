# Writing a NIC driver

A driver using the native SDK can include `<tunix/driver/nic_transport.hpp>`
and construct one `raw_nic::Transport` for each queue worker. Pass the exact
driver incarnation supplied by controlled launch. Keep all transport calls on
the logical owner of that queue. The worker may migrate between CPUs.

Set `DRIVER_CLASS = nic` in the driver's Makefile and include
`/usr/share/tunix/driver-sdk/driver.mk`. Its include path provides the optional
C++ transport implementation. Select a provider-specific `DRIVER_PROFILE` when
using that provider's ABI. The shared-memory protocol and driver contract are
versioned independently of the helper implementation.

## Owner loop

1. Configure the device with the kernel grant. Keep its private DMA arena and
   descriptor rings under driver control. The peer supplies packet buffers
   through kernel-validated mappings.
2. On the scoped control connection, pass each complete control packet and its
   received descriptors to `control()`. Close every received descriptor after
   that call, even on failure. Validate ancillary framing and truncation before
   dispatch. Use `input()` and `output()` for control socket readiness.
3. Capture the notification sequence before scanning. Call
   `tick(backend, saturated)` with a boolean initially false, then `flush(fd)`
   to send pending control replies and notifications. Rescan on saturation.
   Arm the notification and recheck before parking on the IRQ, peer, or stop
   event. The bundled NIC worker illustrates the combined wait.
4. A false return from control, tick or flush terminates that session.
   Stop workers, resolve outstanding DMA and obtain proof of grant retirement
   before calling `retired()`. Peer closure or a timeout cannot supply that proof.

## Hardware queue operations

`tick` is templated on the backend. These operations run directly in the
worker and use its existing queue. No virtual dispatch or RPC is required.

| Operation | Responsibility |
|---|---|
| `pending()`, `capacity()`, `room(length, mss)` | Report outstanding TX and whether a submission fits. MSS is zero for ordinary packets. |
| `submit(request, bytes, length, mss)` | Stage the frame into driver-owned DMA and retain its request identity until completion. Enable TSO on the transport only when the backend implements it. |
| `reap(Result&)`, `failed()` | Return one retired TX result with fields `request`, `length`, and `error`. Return false when empty. Latch device errors separately. |
| `rx_ready(bool last = false)` | Probe RX pressure without consuming a descriptor. The last-slot probe supports optional full-ring diagnostics. |
| `receive(destination, length)` | Copy at most `raw_nic::max_frame` bytes from private DMA and set the actual length. Return the backend's `Receive::frame`, `Receive::empty`, or a failure value. |
| `flush()` | Publish accumulated TX submissions and RX reposts with the ordering required by the device. |

The helper owns SQ/CQ validation, registered-buffer lifetimes, cancellation,
draining and batched completion. When a live RX lane exhausts its credits it
leaves the next device frame pending. Protocol clients may also implement the
wire format directly. Device matching, reset, IRQ acknowledgement, DMA
retirement and any new privileged provider operations remain hardware-specific.

### Deploying a driver

Build against the target core's SDK and keep the driver self-contained. Choose
the provider profile that corresponds to the device interface your code uses.
Sign the final ELF after stripping it. Ship the executable and its detached
`.record` together under `/usr/libexec/drivers/`. Package installation checks
the installed ABI. At controlled launch the kernel authenticates the executable
and checks the running ABI and PCI match before issuing the existing scoped
device grant.

For a locally signed replacement, root enrolls the public key with
`driverctl enroll PUBLIC.pem nic` and selects the installed driver with
`driverctl select VENDOR:DEVICE NAME-drv`. Boot or retire and restart the
device owner to activate the replacement. The private signing key stays with
the builder. Use `driverctl selected VENDOR:DEVICE` to inspect the selection.
