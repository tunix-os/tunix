# Monocypher integration

Unmodified upstream Monocypher **4.0.3**, commit
`ab2b16dd619ad5f6979a4fbe69cfa324a6fcc35f` from
<https://github.com/LoupVaillant/Monocypher>. `upstream.json` records each original
path and SHA-256 for source reproducibility; that manifest hash is not part of
Tunix's signature algorithm suite. Files retain their BSD-2-Clause OR CC0-1.0
license notices; see LICENCE.md. No local vendor patches.

The kernel uses `crypto_ed25519_check` and `crypto_sha512` from the optional
Ed25519 translation unit. The main source supplies curve/verification primitives.
The default `crypto_eddsa_check` uses a different hash and must not replace the
Ed25519 call. Build signing and key generation use host OpenSSL independently.
Only verification, hashing and their dependencies survive kernel section GC;
private keys and signing/key-generation entry points are not needed in the guest.

Both translation units compile with freestanding kernel flags, GPR-only code and
no dynamic allocation. The upstream verifier uses cofactored verification and
rejects out-of-range signature scalars. We retain upstream acceptance semantics;
we do not treat signature bytes as unique identities or claim a stricter point
validation API. The only trusted public key is the build-generated Ed25519 key,
not a key supplied by an executable or userspace. Every fixed-length input is
checked by the Tunix record parser before entering the library.

References: [upstream Ed25519 manual](https://monocypher.org/manual/ed25519),
[RFC 8032](https://www.rfc-editor.org/rfc/rfc8032.html), and
[4.0.3 release](https://github.com/LoupVaillant/Monocypher/releases/tag/4.0.3).
The release includes an upstream signing timing-leak fix; Tunix nevertheless
keeps signing on the host and verifies interoperability with OpenSSL.

Run `make test-service-signing` and `make check-gpr` after any update, followed by
the BIOS/OVMF service-image and explicit service wait-backend profiles. Preserve
the wire algorithm, encoding, malformed-input behavior and vendor hash checks.
