# Cryptographic source provenance

Kernel cryptographic algorithms and their common interfaces live in
`kernel/crypto/` and `kernel/include/kernel/fortuna.hpp`. Device/API policy lives
in `random.cpp`; signature authorization remains in `kernel/security/`.
Existing Monocypher Ed25519/SHA-512 source stays in `third_party/monocypher/`
with its upstream notices. Do not copy those algorithms into individual drivers.

- `kernel/crypto/fortuna.cpp` adapts FreeBSD
  `sys/dev/random/fortuna.c` and the ChaCha counter contract in `hash.c`, revision
  `833d39bd2e38421a14ea489a956261a0fa993fbc` (releng/14.3). The original BSD
  notice is retained at the top of the adapted source. The adaptation selects
  ChaCha20 only, uses caller-owned locking, checks counter exhaustion, widens
  reseed counts, bounds reservations to 4096 bytes and adds independent trusted
  source admission. It preserves pool hashes, reseed selection and rekey ordering.
- ChaCha's round construction was checked against OpenBSD LibreSSL's
  `lib/libcrypto/chacha/chacha-merged.c`, revision
  `ca66f509c660038c9c498650d232ce8d0fa5d470`, marked public domain by D. J.
  Bernstein. LibreSSL uses a 64-bit counter/64-bit nonce interface; Tunix follows
  FreeBSD Fortuna's 128-bit counter instead. SIMD lanes compute independent
  blocks of this same construction.
- SHA-256 is a small original FIPS 180-4 implementation. LibreSSL `sha256.c`
  (OpenBSD revision 1.38) was consulted for round and padding conventions; its
  source was not imported. Host differential tests use the host libcrypto's
  SHA-256 and ChaCha20 as independent implementations. Libcrypto is a test-only
  dependency, never linked into Tunix.

FreeBSD source: https://github.com/freebsd/freebsd-src/tree/833d39bd2e38421a14ea489a956261a0fa993fbc/sys/dev/random

LibreSSL reference: https://github.com/openbsd/src/blob/ca66f509c660038c9c498650d232ce8d0fa5d470/lib/libcrypto/chacha/chacha-merged.c

No general TLS, certificate, AEAD or public cryptographic library API is provided.
Review LibreSSL and existing consolidated primitives before adding algorithms.
