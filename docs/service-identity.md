# Service identity and initial kernel authority

The accepted initial architecture makes the kernel the chief grant authority for
first-party OS services. A build-approved executable identifies a service role;
a compiled kernel role profile will define its maximum hardware, resource,
privileged-operation and protected-service-publication permissions. The kernel
will authorize particular running instances through a controlled launch path.
Being signed will not make ordinary exec acquire those permissions.

This replaces a userspace manager hierarchy as the next required milestone.
Delegation to a future policy service remains possible within an explicit kernel
ceiling. That service need not possess the build-signing private key. Ordinary
applications and private IPC services do not require OS-service endorsement.
Device discovery, complete ownership, reviewed providers, resource budgets,
IOMMU/IRQ protection and retirement remain mandatory after image authentication.

## Stages and current scope

1. **Image authentication:** Ed25519 verification of a domain-separated service
   record containing the full ELF's SHA-512 digest, role, ABI versions and build
   identity. Implemented for embedded init and EDU driver images. Both are checked
   in ordinary kernel thread context before any userspace execution. A failed
   check stops startup. Exact immutable image spans subsequently identify the
   verified role without rehashing on every exec. This supplies identity only.
2. **Compiled role profiles:** define hardware-policy eligibility, budgets,
   protected publication/connect permissions, permitted privileged operations and
   instance limits. These are not implemented by stage 1. Existing laboratory
   manager/ticket grants remain unchanged while the new authority path is built.
3. **Controlled service launch:** kernel-approved boot/start/restart entries,
   controlled arguments/environment/descriptors, and instance ownership bound to
   process incarnation and image epoch. An ordinary invocation of a signed file
   must not claim an OS service role. Initially use static executables without
   unapproved interpreters, shared libraries or plugins. Successful exec drops
   role authority; failed pre-commit exec preserves the old instance.
4. **Grant and publication integration:** issue existing restricted hardware and
   IPC handles from the role profile, reserve protected service identities, and
   connect role loss to existing revoke/retirement/quarantine accounting. Runtime
   device queues and IPC do not perform cryptographic verification.

The signature verifies build endorsement, not physical isolation or runtime
correctness. A compromised first-party service remains confined by its granted
capabilities. The trust root here assumes the executing kernel is trusted; this
work does not add GRUB/UEFI Secure Boot or pre-kernel DMA protection.

Ed25519 and SHA-512 are the selected signature/hash algorithms. Use
ChaCha20-Poly1305 for future AEAD requirements. Image endorsement does not need
encryption, so this stage introduces no AEAD protocol or key/nonce lifecycle.

## Signed record version 1

`tools/sign_services.py` emits detached 224-byte records. Fields are explicitly
little-endian; no native C/C++ struct layout is serialized. Ed25519 signs the
first 160 bytes verbatim. The record is not Ed25519ph, Ed25519ctx, or Monocypher's
BLAKE2b-based EdDSA. SHA-512 hashes every byte of the final ELF, including loader
metadata and nonloaded sections; stripping or changing the ELF requires re-signing.

| Offset | Bytes | Meaning |
| --- | --- | --- |
| 0 | 16 | Domain separator: ASCII `TUNIX-SERVICE` followed by three zero bytes |
| 16 | 4 | Record format version: 1 |
| 20 | 4 | Signed payload length: 160 |
| 24 | 4 | Algorithm suite: 1 = PureEd25519 + ELF SHA-512 |
| 28 | 4 | Role: 1 = init, 2 = EDU driver |
| 32 | 4 | Required image ABI: 1 |
| 36 | 4 | Required role-policy ABI: 1 (reserved for the upcoming profile contract) |
| 40 | 8 | Exact ELF byte length, nonzero and at most 64 MiB |
| 48 | 32 | Build identity |
| 80 | 64 | SHA-512 of the ELF |
| 144 | 16 | Reserved, must be zero |
| 160 | 64 | Ed25519 signature over bytes 0 through 159 |

The kernel separately embeds a 64-byte trust object: a 32-byte Ed25519 public key
followed by the expected 32-byte build identity. The expected role comes from the
kernel's embedded-image entry, not the supplied record. Unknown versions, suites,
roles, reserved bits, lengths, ABI versions and build identities are rejected.
The signature is checked before hashing the bounded ELF. Authentication cannot
be downgraded to unsigned execution for either registered service image.

`kernel/security/service_verify.cpp` is the allocation-free checked-byte verifier;
host tests compile the same implementation. `service_image.cpp` verifies the
permanent read-only embedded backing and publishes readiness only after the entire
set succeeds. The loader's identity lookup accepts unsigned ordinary images but
does not grant any authority to them or to verified images. A mutable filesystem
will need owning immutable image snapshots and authenticated dependency handling;
pathname caching is not a supported replacement for this binding.

## Build key lifetime

OpenSSL generates the Ed25519 key and signs records on the host. OpenSSL 3.x with
Ed25519 `pkeyutl -rawin` support is a build dependency; Python uses only its standard
library. Kernel verification uses pinned Monocypher 4.0.3's optional Ed25519/SHA-512
implementation, with no host-library dependency. See
[the vendor integration](../third_party/monocypher/README.tunix.md).

Each `BUILD_DIR` owns `service-signing/keys/`: an owner-only directory containing
`private.pem` (0600) and a random 32-byte `build-id`. Initial publication is atomic,
and a file lock serializes separate signing processes. Existing incomplete or
invalid key material is rejected rather than repaired by silently replacing a key.
Incremental builds reuse the key and build identity. Signing output is replaced
only when its bytes change, so unchanged verification metadata does not relink
the kernel. Build variants intentionally have independent identities.

Only `trust.bin`, `init.record` and `edu.record` are embedded. Private material is
never passed as command-line data or included in kernel artifacts. The host build
directory is trusted: its owner can already replace kernel source and artifacts.
Development keys remain there for incremental signing; do not distribute that
directory as a release artifact. `make clean` removes its key along with all other
build artifacts, so the next clean build creates a new identity. External key
stores, stable release signing, rotation and rollback policy are future work.

## Validation

`make -j2 test-service-signing` runs ASan/UBSan against the production verifier,
RFC 8032 known answers, SHA-512 padding/block/large-input comparisons, every-byte
record/trust tampering, malformed bounds, image changes, role/ABI/build binding,
OpenSSL interoperability, stable/concurrent key reuse and missing/insecure keys.
It also checks vendored file hashes and compiles the kernel implementation.
It is part of `make test`; `check-gpr` covers both vendor translation units.
Unused signing/key-generation primitives are discarded from the kernel link.

`test-service-images` and `test-service-images-uefi` run two-vCPU KVM boots of a
production service-demo image, followed by altered signature, executable and
public-key images. The real guest must stop before userspace on every altered
image. Serial/command/image-hash evidence remains under BUILD_DIR. These checks
authenticate images; they do not qualify the unimplemented role grants.
