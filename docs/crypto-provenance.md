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
| SHA-256 | Original FIPS 180-4 implementation. OpenBSD `sha256.c` revision 1.38 was consulted for rounds and padding. | Host differential tests compare SHA-256 and ChaCha20 to host libcrypto. |

The kernel primitives serve randomness and signature checks. Applications needing TLS or a general cryptographic API use the separately [ported OpenSSL libraries](https-ports.md).
