# Cryptographic source provenance

Kernel cryptographic algorithms and their common interfaces live in
`kernel/crypto/` and `kernel/include/kernel/fortuna.hpp`. Device/API policy lives
in `random.cpp`; signature authorization remains in `kernel/security/`.
Existing Monocypher Ed25519/SHA-512 source stays in `third_party/monocypher/`
with its upstream notices. Do not copy those algorithms into individual drivers.

| Primitive | Source and relationship | Tunix implementation |
| --- | --- | --- |
| Fortuna | Adapted from FreeBSD releng/14.3 `fortuna.c` and the counter contract in `hash.c`. The adapted source retains the BSD notice. [Pinned FreeBSD revision](https://github.com/freebsd/freebsd-src/tree/833d39bd2e38421a14ea489a956261a0fa993fbc/sys/dev/random) | Preserves pool hashes, reseed selection and rekey order. Uses ChaCha20, caller-owned locking, checked counter exhaustion, wider reseed counts, 4,096-byte reservations and separate trusted-source admission. |
| ChaCha20 | Round construction checked against D. J. Bernstein's public-domain implementation in LibreSSL. [Pinned OpenBSD revision](https://github.com/openbsd/src/blob/ca66f509c660038c9c498650d232ce8d0fa5d470/lib/libcrypto/chacha/chacha-merged.c) | Uses FreeBSD Fortuna's 128-bit counter. LibreSSL exposes a 64-bit counter and 64-bit nonce. SIMD lanes compute independent blocks. |
| SHA-256 | Original FIPS 180-4 implementation. OpenBSD `sha256.c` revision 1.38 informed the scalar rounds and padding. The assembly follows the [Intel SHA instruction reference](https://www.intel.com/content/dam/develop/external/us/en/documents/intel-sha-extensions-white-paper-402097.pdf#page=12). | The streaming API processes complete 64-byte blocks in place. Only partial blocks pass through the context buffer. |

The kernel primitives serve randomness and signature checks. Applications needing TLS or a general cryptographic API use the separately [ported OpenSSL libraries](https-ports.md).

## SHA-256 execution paths

The C++ implementation in `kernel/crypto/sha256.cpp` owns padding, byte order
and erasure. The two entry points built from `kernel/arch/x86_64/sha256_ni.S`
share the same rounds. Every admitted CPU supports SHA-NI and SSSE3.

| Caller | Compression and state ownership |
| --- | --- |
| Early kernel, interrupt handlers, deferred callbacks | Scalar code using general registers. Early calls need no CPU-local state. |
| Kernel threads after SMP admission | SHA-NI on resident buffers. Each call borrows XMM0–8 for at most one page of input. See [extended-state ownership](x86-execution.md#interrupt-and-extended-state-ownership). |
| `user-srv` and hardware survey init | SHA-NI using caller-saved registers. The userspace ABI permits the routine to clear its working registers on return. |

`make test-fortuna` compares both compression paths with host libcrypto on
SHA-capable hosts. `make test-xstate` hashes with live register patterns across
the supported state-save formats.

Use `make benchmark-sha256` for resident kernel throughput and small-message
latency. It times initialization through final erasure, discards one warm-up
interval and reports seven samples and their median. The 1 MiB cases compare
one update with page-sized updates. They exclude disk I/O and digest cache hits.
Set `SERVICE_BENCH_VCPU_CPUS` and `SERVICE_BENCH_HELPER_CPUS` to disjoint host
CPUs. The placement report is in `build/sha256-benchmark/affinity.json`.
