# Secure randomness and cryptographic primitives

Tunix exposes `getrandom`, `getentropy`, `arc4random`, `arc4random_buf` and
`arc4random_uniform`, plus `/dev/random` and `/dev/urandom`. The kernel owns a
FreeBSD-derived Fortuna generator. Both devices use that generator and the same
initial-readiness policy; neither returns weak bytes before seeding.

## Construction and ownership

The adaptation preserves FreeBSD's 32 SHA-256 pools, exponentially spaced pool
selection, 100-ms minimum interval between subsequent reseeds, double hashing,
ChaCha20 output, 128-bit counter and rekeying between requests. Output reservations
are bounded to 4096 bytes. A short IRQ-safe lock protects pool/key/counter updates;
reserved output is generated outside it. Copies to userspace and readiness waits
never hold that lock. Temporary output, keys and saved extended state are erased.

Cryptographic implementations are consolidated under `kernel/crypto/`. Existing
Monocypher imports remain in their vendor directory; service-signature policy
uses those implementations rather than duplicating them. See
[provenance](crypto-provenance.md) for exact FreeBSD and LibreSSL references
and intentional differences. For TLS and general-purpose cryptography in applications, see the [OpenSSL port](https-ports.md).

## Source trust and readiness

| CPU observation | Collector action |
| --- | --- |
| RDSEED advertised | Prefer RDSEED. Check carry and bound retries. If collection fails, retry later on the same qualified CPU. |
| RDSEED absent, RDRAND advertised | Accept carry-checked RDRAND under the documented fallback trust policy. The two instructions share a hardware trust root. |
| 64 bytes successfully collected from the selected source | Mark Fortuna ready. This threshold counts bytes collected, independent of the source's actual entropy per byte. |
| Neither source succeeds | Reads block or return `EAGAIN` in nonblocking mode. Programs that need secure allocator cookies may block during startup. |

The boot log records source availability, fallback selection and readiness. The collector retries every 100 ms and feeds hardware samples to pool zero and rotating higher pools. Supplemental RDRAND, clock samples, predictable counters and writes to random devices cannot establish readiness by themselves.

Trust in the CPU source is a policy assumption. Tunix has no persistent seed file or VM generation-change protocol. Cryptographic stream independence after a VM clone or snapshot rollback remains unqualified.

## API contracts

| Interface | Before readiness | Result and limits |
| --- | --- | --- |
| `getrandom(buf, size, flags)` | Blocking calls are interruptible. `GRND_NONBLOCK` returns `EAGAIN`. | Once ready, valid requests through 256 bytes complete without signal-shortening. Larger requests can return a partial count and bad memory can fail. `GRND_RANDOM` selects the same generator. Unknown flags return `EINVAL`. |
| `getentropy` | Retries interruptions while waiting. | Returns zero on complete success or −1 with errno. Requests above 256 bytes fail with `EINVAL`. |
| `arc4random*` | Obtains kernel output. | No-error-return functions fail closed on unrecoverable errors. `arc4random_uniform` uses rejection sampling. Libc keeps no secret stream state that raw fork, fork, exec or shared-VM callers could duplicate. |
| `/dev/random`, `/dev/urandom` | Support `O_NONBLOCK` and poll. | Read with `read` or `readv`. Writes mix supplemental bytes without establishing readiness. The devices expose neither secret generator state nor a seek position. |

Libc allocator cookies, `mkstemp` and [user ASLR](process-address-space.md#executable-layout-and-aslr)
use Fortuna. Before init, a short first sample can be retried by the collector
for up to one second. Default builds stop visibly if there is no trusted seed.
The unseeded device test explicitly disables userspace ASLR. Kernel
VM fixtures created before seed admission have deterministic starts and
cannot enter an ordinary production user image.

## Acceleration and validation

Fortuna pool updates and reseeds use the shared
[SHA-256 implementation](crypto-provenance.md#sha-256-execution-paths).

ChaCha uses the common CPU and enabled xstate features of all admitted CPUs.
The generator takes the widest **complete** batch that fits the remaining
reservation. The scalar path handles any final partial block and discards
its unused bytes. No batch may extend into the next reservation.

| Available backend | Bytes per batch | Blocks |
| --- | ---: | ---: |
| AVX-512 with AVX2 | 1,024 | 16 |
| AVX2 | 512 | 8 |
| Scalar | Up to 64 | 1 |

For example, a 1,536-byte request can use one wide and one narrow vector batch
inside a single save/restore pair. Preemption stays disabled while a per-CPU
slot holds the caller's full extended state. The kernel restores that state and
erases the slot before releasing preemption. This scope only touches resident
kernel buffers. Copyout happens separately.

Interrupts, deferred work and CPUs without usable state storage use scalar
output. Rekeying always uses the scalar implementation and a separate counter.
All paths erase the full temporary buffers, including unused output.

`make test-fortuna` checks SHA-256 and ChaCha against host libcrypto, SIMD byte
identity, counter carries, seed refusal and rekey/reseed behavior under sanitizers.
`make test-userspace` covers devices, scatter/gather, errors, concurrent/forked
callers, uniform bounds and live SIMD preservation across the syscall.

Both tests below mask RDSEED and RDRAND. They require the kernel to
report its fallback placement and Fortuna to report an unseeded state.

| Target | Required outcome |
| --- | --- |
| `test-aslr-unseeded` | The ordinary userspace ASLR policy stops boot before init with a missing-seed diagnostic. |
| `test-random-unseeded` | An explicit `USER_ASLR=0` build continues into device tests for `EAGAIN`, unreadable poll state, untrusted writes and interruption of a blocked read. |

Required, AUTO and masked service profiles exercise the surrounding lifecycle. Statistical
output checks are not a substitute for cryptographic review.

When Fortuna is seeded, exec places 16 fresh bytes on the new user stack
and publishes their address through `AT_RANDOM`. Libc uses one word for
GCC's stack protector and clears its low byte. An unseeded diagnostic boot omits
`AT_RANDOM` and uses a fixed terminator guard, which provides no randomness.
Fork inherits the parent's guard so existing protected frames remain valid.

[Cryptographic source provenance](crypto-provenance.md)
