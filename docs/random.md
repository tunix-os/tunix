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
and intentional differences. There is no public general-purpose crypto/TLS API.

## Source trust and readiness

The collector prefers RDSEED. If CPUID does not expose RDSEED, the approved fallback
accepts RDRAND as the initial hardware trust source. Each instruction has bounded
carry-checked retries. Readiness requires 64 bytes of successful hardware output;
this is a collection threshold, not a claim of 512 independent bits of entropy.
RDSEED and RDRAND share a hardware trust root. An advertised but failing RDSEED
source is retried later; it does not silently select the fallback.

The boot log identifies availability, fallback selection and initial readiness.
The collector stays on its qualified CPU and retries every 100 ms. Hardware
samples feed pool zero and rotating higher pools. RDRAND and clock samples also
supply supplemental input. Clock values, predictable counters and device writes
cannot establish readiness. No software test proves the hardware RNG healthy;
trusting the advertised CPU source is an explicit policy assumption.

If neither source works, random reads block or return EAGAIN when nonblocking.
Allocator-cookie initialization also needs secure randomness and can consequently
block application startup. No persistent seed file or VM generation-change
protocol is implemented. Snapshot rollback/VM cloning therefore is not qualified
for cryptographic stream independence. These limits must not be bypassed with
clock-only seeds.

## API contracts

- `getrandom(buf, size, flags)` accepts `GRND_NONBLOCK` and `GRND_RANDOM`; the latter
  selects the same generator. Unknown flags return EINVAL. Before readiness,
  blocking calls are interruptible and nonblocking calls return EAGAIN. Once
  ready, valid requests of at most 256 bytes complete without signal-shortening;
  larger requests can return a partial count. Bad user memory can still fail.
- `getentropy` returns zero on complete success and -1 with errno on failure.
  Its maximum request is 256 bytes; larger requests return EINVAL. It retries
  interruptions while waiting for initial readiness.
- `arc4random*` uses kernel output without caching secret state in libc. Raw fork,
  ordinary fork, exec and shared-address-space callers cannot inherit duplicated
  cached streams. The no-error-return APIs fail closed on unrecoverable errors.
  `arc4random_uniform` uses rejection sampling to avoid modulo bias.
- The two character devices support ordinary read/readv, O_NONBLOCK and poll.
  Writes mix supplemental input without granting readiness authority. They do
  not expose seed/key/pool state or seekable file positions.

Libc allocator cookies and `mkstemp` now request secure randomness. VM layout
selection uses Fortuna when ready; early boot VM fixtures retain the documented
non-cryptographic fallback. Layout unpredictability is therefore not an
unconditional boot guarantee.

## Acceleration and validation

Ordinary kernel and IRQ code remains GPR-only. Explicit AVX2/AVX-512 ChaCha
routines require admitted common CPU/xstate capabilities. A bounded scope saves
full extended state in a per-CPU slot sized during initialization, disables
preemption, generates into resident kernel storage, and restores and wipes the
slot before releasing preemption. It never allocates, waits or accesses user
pointers. Calls in interrupt context or without allocated slots use scalar code.
Explicitly SIMD-enabled handlers preserve the interrupted state through normal
IRQ policy.
Requests below 2048 bytes use scalar code; larger chunks use AVX2 or optional
AVX-512. A pinned 9950X host comparison including XSAVEC/XRSTOR and buffer
erasure informed this threshold; it is not an Intel hardware qualification. These are conservative implementation thresholds,
not a claim of optimal tuning on every supported CPU.

`make test-fortuna` checks SHA-256 and ChaCha against host libcrypto, SIMD byte
identity, counter carries, seed refusal and rekey/reseed behavior under sanitizers.
`make test-userspace` covers devices, scatter/gather, errors, concurrent/forked
callers, uniform bounds and live SIMD preservation across the syscall. `make test-random-unseeded` masks both CPU entropy instructions and checks
EAGAIN, unreadable poll state, untrusted writes and signal interruption of a
blocked read. Required, AUTO and masked service profiles exercise the surrounding lifecycle. Statistical
output checks are not a substitute for cryptographic review.

When Fortuna is seeded, exec places 16 fresh bytes on the new user stack
and publishes their address through `AT_RANDOM`. Libc uses one word for
GCC's stack protector and clears its low byte. An unseeded boot omits
`AT_RANDOM` and uses a fixed terminator guard, which provides no randomness.
Fork inherits the parent's guard so existing protected frames remain valid.

@subpage md_docs_2crypto-provenance "Cryptographic source provenance"
