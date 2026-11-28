# NIC SQ/CQ v1 private contract

N2 private transport contract, used by the controlled NIC/network roles.
This is not an application Internet-socket ABI.
`nic_contract.hpp` fixes the data records; setup and cancellation use the admitted
control connection as specified below.

## Queue and identity

Every attachment is bound to a controlled driver incarnation and its own mapping
set. Every direction has an SQ and CQ with separate producer/consumer cursor pages.
Each cursor is written only by its owner. RX and TX use different queue identities;
interface labels, pool-local integers and correlation cookies cannot select a peer.
Queue sizes are powers of two from 2 through 32,768. Two minimum-size packet
slots fit in one backing page, and 32,768 is the largest power of two
representable by the v1 geometry reply's 16-bit depth fields. Cursor difference is unsigned
modulo 2^64 and must not exceed capacity. Advance cannot exceed published work.
Read shared descriptors into private snapshots; validate all fields from that
snapshot. Corrupt framing/cursors terminate the queue through control lifetime.

Requests start at 1 and increase strictly within a queue. Before request or lease
identity exhaustion, stop admission and establish a fresh queue; these identities
never wrap. Ring cursor wrap is independent of request identity. Unsupported opcodes,
nonzero reserved fields and flags fail admission. A valid consumed request gets one
terminal CQE; failed validation that destroys framing instead closes the queue.

## Buffers and ownership

Registration fixes buffer object, extent, access direction and attachment. SQEs
carry only registered IDs and checked offset/length ranges. A lease cannot be in
flight twice. Individual registration requires strictly increasing nonzero buffer IDs.
Dense banks instead occupy consecutive slots. An acknowledged whole-tail bank
withdrawal allows its slots to be backed again. Request and lease IDs increase
across every such replacement. An SQ producer relinquishes byte
access when publishing, including before the driver has consumed the record.

TX length is one whole frame within negotiated bounds. Initial RX posting requires
room for the negotiated maximum frame: truncating a packet silently is forbidden.
The driver reserves private request state and terminal CQ capacity before consuming
a valid submission. RX owns the posted buffer until a terminal result returns it.
TX owns the submitted bytes until descriptor completion and all driver access end.
Hardware completion is not remote delivery. CQ consumption releases result credit;
it does not itself repost an RX buffer. A new post uses a fresh lease identity.

Valid operation failure returns a positive native errno, zero length and the exact
request/cookie/lease/buffer. Successful TX returns the original frame length;
successful RX returns actual frame length. Initial metadata flags are zero. Future
offload metadata requires negotiated capabilities and a versioned extension.

## Queue pressure, cancellation and loss

Full completion capacity stops admission, never overwrites unread CQEs. Posted RX
requests have reserved terminal capacity; while a live lane lacks credit, leave frames in its finite hardware ring and continue TX/control work. Fair work budgets prevent RX flood from
starving timers or retirement. Completion order may differ from submission order;
per-flow transmit enqueue ordering is separately maintained by the owner.

Cancellation identifies the attachment, queue and request, not the cookie. Its
acknowledgment cannot serve as the target's terminal completion or proof of no
transmission. A queued request cancelled before hardware commitment returns
ECANCELED; an already committed TX may complete normally. Exactly one target
result wins. The control record is specified below.

Timeout or lost control lifetime never fabricates buffer return. Stop admission,
close the incarnation, retire CPU access and drain device access under the existing
DMA grant protocol. Uncertain access retains backing and charges under quarantine.
A replacement cannot adopt old queue identity. Unaffected attachments keep running
unless their shared hardware containment scope requires shutdown.

## Validation

Validate layout with native and host compilers. Test wrap, stale identities, invalid
ranges, duplicate leases, zero/nonzero reserved fields, completion reordering,
full CQ, RX starvation, cancellation/completion races and peer loss. These cases
use the N2 private queue state machine and ring adapter in `nic_queue.hpp` and
`nic_ring.hpp`; `nic_control.hpp` decodes private control snapshots. Host and native
fixtures qualify these primitives. Kernel enrollment, delegation and real shared NIC traffic are qualified separately
by `test-nic-multi[-uefi]`. Its Internet fixture enrolls a 128-entry ring,
funds 128 RX slots, withdraws idle posts down to eight, then grows to 64 before
retirement. Native enrollment tests both depth endpoints and maps a packet object
larger than 64 KiB. The host ledger test fills 32,768 entries and reuses withdrawn
slots after CQ consumption.

## Control records and admission

The 64-byte Control envelope and operation payloads are defined in nic_contract.hpp.
Control sequences start at 1 and never wrap. Flags are exactly 0 (request) or 1
(reply); all reserved fields are zero. Framing is exact envelope plus payload,
with no trailing bytes. Errors are positive native errno and have no payload or
transferred handles. Successful replies echo identity and operation, with no
payload unless specified below. Requests carry error=0. The identity must match
an already admitted driver/attachment/queue tuple; it is not self-authenticating.
The delegated network owner obtains this identity from kernel queue CREATE;
the driver verifies it through ATTACH against the accepted connection before
exchanging setup records. No caller-provided shared object can replace a queue page. Packet or control fields cannot mint authority.

| Operation | Request payload / handles | Success condition |
| --- | --- | --- |
| SETUP | Setup / no handles | Exact kernel-enrolled six-component bundle attached through the authenticated transport |
| REGISTER_BUFFER | RegisterBuffer / one shared object | New nonzero ID and checked nonempty interval registered for the queue direction |
| UNREGISTER_BUFFER | RegisterBuffer with only buffer nonzero / none | No in-flight lease or queued terminal result references it; otherwise EBUSY |
| REGISTER_BANK | Bank / one fixed shared object | Append consecutive 2048-byte slots covering exactly one distinct object; direction fixes mapping rights |
| UNREGISTER_BANK | Bank / none | Remove one complete tail bank after all leases and CQ references retire |
| CANCEL | Cancel / none | Exact live target selected before commitment; target CQE will carry ECANCELED |
| DRAIN | Cancel with target_request=last published data request / none | Admission sealed at that fence; all admitted work through fence has terminal results and device access ended |
| CLOSE | empty / none | Admission sealed, queued work cancelled where possible, CPU/device access retired |
| QUERY | empty / none | Reply carries Statistics: TX/RX completions, drops without a live RX lane, peak committed TX |

Zero data fence is valid for an empty queue. Before DRAIN the producer stops SQ
publication and cannot resume it; only CLOSE may follow. A fence below already
consumed work is invalid. Completion draining must continue during DRAIN; waiting
for its response while refusing to consume the CQ can deadlock and is forbidden.
The receiver reserves a control-reply slot independent of data completion credit.
Only one control RPC is outstanding per connection. SETUP may select directional shared notifications on the TX lane; see
`docs/nic-notifications.md` for counter/ticket ownership and park ordering. Zero
features retain one-byte zero scan hints. Both modes accept hints during deferred
DRAIN. Control and shared hint paths have no mutual FIFO ordering.
No blocking RPC or allocation occurs under shared queue/descriptor table locks.

Initial shared-object mappings must cover exactly the negotiated ring extents:
entries*64 bytes of records and one page per cursor. Entry arrays are page-rounded;
unused tail bytes are never descriptors. Cursor pages require zero reserved bytes.
The producer can write only its entries/cursor pages, the consumer only its cursor;
CQ reverses these roles. Components have disjoint extents in two backing objects grouped by write owner;
there are no unauthorized writable aliases under the trusted binding policy.
The first cursor cache line keeps zero reserved bytes. Negotiated directional
notification state occupies cache lines at offsets 64 and 128 of the SQ cursor
pages, outside that cursor record. Queue state remains private to each peer.
Buffer registration forbids overlapping intervals of the same backing object,
including aliases under different handles, until prior registration is retired.

CANCEL reports ENOENT if the target is absent/retired and EALREADY if committed or
already terminal. Its response does not release the buffer; only the target CQE
or proved whole-queue retirement does. Failure to receive the response means an
unknown result, never permission to retry a transmitted frame. CLOSE can encounter
retirement failure: report EIO through control lifetime and retain uncertain backing,
not a successful close acknowledgment. Safe retirement may reclaim data results
without individual CQ delivery only after the closed incarnation is observable.

Queue depth is fixed for the lifetime of an enrolled mapping. Legacy QUEUE_OPEN
retains its reserved bytes. QUEUE_GEOMETRY additionally reports separate TX/RX
depth recommendations; the client and driver still validate actual kernel
geometry at SETUP. Individual registrations and dense banks are mutually
exclusive within a lane. Fixed packet objects are charged to the wired backing
budget and their byte extents must fit the 32-bit BUFFER_MAP result. Multiple
banks may back the same lane. Ordinary TX and RX carry 60–1514-byte frames independently of the hardware
descriptor count. QUEUE_CAPABILITIES extends the geometry reply with a 64-bit
feature mask. A mutually enabled TCPv4 segmentation bit on TX selects 16 KiB
TX slots. A submission with that flag carries MSS in reserved[0]. The driver
checks lengths, offsets, IPv4 DF, and TCP data flags in its private DMA copy
before building descriptors. One completion returns the whole lease. Legacy
openings, RX, and providers without the feature retain 2 KiB bank slots.

Temporary exhaustion of a live lane's RX credits leaves completed frames in
private hardware buffers. The driver resumes delivery after repost; it still
drains/discards for absent or closing lanes. This does not prevent finite-ring
hardware overflow. Qualification checks retained burst contents before proceeding
to full-CQ cancellation and drain tests.
