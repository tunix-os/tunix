# N0 ownership and lifetime decisions

These decisions close the design review for the initial native runtime. They are
implementation obligations, not evidence that unported FreeBSD code is safe with
locks removed. Native algorithms must retain the original locks/assertions until
all relevant entry paths have been converted and their runtime tests pass.

| Source entry/boundary | Native ownership decision | Required evidence |
| --- | --- | --- |
| in_pcblookup and hash/SMR variants | Lookup holds a short shard lock, pins a live publication, then drops the lock before enqueue. Owner rechecks logical closing state. No pointer survives on generation alone. | N1 lookup/remove/last-reference race, delayed consumer and stale token rejection |
| in_pcbbind_setup / in_pcbconnect_setup | Ordered bind shards serialize address/port reservation, including wildcard conflicts. Reserve before publishing flow lookup; roll back failed connection preparation without leaking a port. | N4 duplicate/wildcard bind races, OOM after reservation, ephemeral port exhaustion |
| tcp_usrreq send/receive/close | All mutations become owner commands. Broker file pins outlive commands. Descriptor retirement is separate from protocol object lifetime. A command never blocks waiting for another worker while holding socket state. | N4/N5 close versus I/O; N6 direct/mediated equivalence and partial-copy results |
| tcp_reass / tcp_reass_flush | Connection owner owns segment entries and their packet references. Append/merge paths transfer or release buffers exactly once; delivery transfers payload into receive storage. Flush frees every entry and zeros byte/entry charges. | N1 pool failure/remote frees; N5 overlap/duplicate/merge/flush with exact recovery |
| tcp_sackhole_alloc/free / tcp_free_sackholes | Per-connection hole quota plus reserved service credits precede allocation. OOM takes the protocol's fallible branch. Local counters remain owner-only; global credits use bounded atomic accounting. | N1 quota reservation races; N5 scoreboard overflow and recovery after close |
| tcp_output / tcp_respond | Output consumes a packet under a documented result contract. Transport acceptance and retransmission storage are different references. Driver TX completion cannot release TCP's retransmission copy. Challenge-ACK suppression still consumes its incoming packet. | N2 completion reordering; N5 retransmit after TX completion and rate-limit leak regression |
| tcp_timer_enter / tcp_timer_activate | Timer nodes hold object references. Dispatch claims on owner; stopped timers are excluded from next-deadline arithmetic. Callback can destroy logical connection state; do not touch it afterward without a retained reference. | N1 cancel/rearm/dispatch races, zero/maximum deadline, stale callbacks and shutdown drain |
| syncache add/respond/expand/destroy | Bucket owners retain listener incarnation/pins and reserved backlog credits. Expansion installs a child only after allocation succeeds. Stop/drain secret, pause and bucket timers before releasing listener/storage. | N1 timer drain; N5 SYN flood quotas, listener close during expansion, cookie secret rollover |
| tcp_twstart and TIME_WAIT expiry | FD and full socket storage can retire independently; retained tuple/timer state stays charged until expiry. Reuse policy remains protocol-validated, not allocator reuse. | N5 port reuse, simultaneous close and TIME_WAIT expiry without ABA |
| ip_reass | Reassembly owner keys include ingress attachment/domain. A fragment insertion owns its packet, charges bytes and entries, and on rejection releases exactly those references. Timeout/overlap eviction retires the entire selected queue. | N3 fragment overlap, expiry, ID collision across NICs, OOM and shutdown |
| udp_append and UDP input/output | A datagram has one owning socket queue. Input validates full tuple for connected sockets before admission. Copying for multiple recipients requires separate references/credits; unimplemented multicast delivery is rejected. | N4 wrong-peer connected UDP, whole-datagram admission and truncation |
| ip_output / ARP resolution | Route/interface snapshot stays pinned through selection; neighbor pending lists own bounded packet references. Link loss invalidates generation and releases or reports pending output, never retargets to a new driver incarnation. | N2 independent driver loss; N3 same neighbor address on two links and route replacement |
| ICMP error delivery | Validate quoted header and matching transport tuple before owner lookup. Copy needed error metadata while input is owned, then release it. No pointer into a freed quoted packet reaches transport callbacks. | N3 truncated/spoofed quotation and PMTU bounds; N5 close/error race |
| mbuf external backing | Native packet lease distinguishes header, payload and DMA references. Pool slots return only after every owning reference ends. Remote free queues return to allocator owner without synchronous cross-owner calls. | N1 stale/duplicate free, two-owner pressure and exact shutdown recovery |

## Lock ordering and reclamation

Initial runtime uses owner confinement and short sharded publication locks, not a
new lock-free PCB database. Acquire multiple shards by increasing immutable shard
ID; never hold them across queue waits, allocation, user copy, driver IPC or timer
callbacks. Prepare memory/credit outside locks and revalidate revision on commit.
If a read-mostly epoch optimization is later introduced, its retired-byte bound,
preempted-reader behavior and grace-period tests are a new explicit prerequisite.

Disconnect publishes closing before lookup removal. Remove discoverability, stop
new submissions, drain/cancel owner work, retire timers and release owned queues,
then drop publication pins. Already queued messages retain private references but
cannot reopen a closing object. Process/provider loss revokes external mappings
independently; uncertain CPU/DMA access retains its own backing and quota charges.
No reference count is inferred from the number of live file descriptors.

N1 must reserve result/retirement capacity before accepting work. Teardown uses
preallocated bookkeeping; it cannot rely on allocating a cancellation object at
OOM. The first implementation must test at least two owners with forced scheduling
points, rather than claiming owner confinement from a single-threaded fixture.

## Multihomed initial policy

Use one configured network domain with multiple driver attachments. Reject
ambiguous duplicate local IPv4 address configuration initially. Accept unicast
local delivery only for an address assigned to the ingress interface (loopback is
separate); document this strong-host policy in configuration. Choose the longest
prefix route, then metric, then immutable interface identity for a deterministic
tie.

An explicitly bound source must remain valid for the selected egress; otherwise
return an error rather than silently substituting an address. Neighbor and fragment
state remains interface-scoped. Forwarding is disabled. These are native policy
choices, not implied FreeBSD defaults, and require N3 tests before live exposure.

## N5 concrete storage profile

The TCP adaptation implements the obligations above with prepaid per-owner
connection/SYN-cache tables and per-connection byte/bitmap windows. It therefore
has no fallible mbuf, reassembly-node or SACK-hole allocation on packet input.
SACK hints never release bytes and are discarded on RTO; NewReno remains the
congestion/recovery policy. Inline owner deadlines replace queued callbacks for
TCP, so table retirement cannot race a timer reference.

Full connection backing
remains charged through TIME_WAIT instead of using a compact timewait allocation.
SYN-cache pressure drops new SYNs; SYN cookies are not enabled. These are concrete
native substitutions for the earlier allocation ledger, not removed quota or
lifetime checks. See `TCP-PORT.md` for the adapted boundaries and test status.
