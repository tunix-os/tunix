# Service identity and initial kernel authority

The accepted initial architecture makes the kernel the chief grant authority for
first-party OS services. A build-approved executable identifies a service role;
a compiled kernel role profile defines its maximum hardware, resource,
privileged-operation and protected-service-publication permissions. The kernel
authorizes particular running instances through a controlled launch path.
Being signed does not make ordinary exec acquire those permissions.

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
2. **Compiled role profiles:** implemented metadata and checked policy helpers
   define hardware-policy eligibility, budgets,
   protected publication/connect permissions, permitted privileged operations and
   instance limits. Boot validates the complete table before publishing image
   identities. Instance accounting is implemented in stage 3; device/publication
   issuance and their resource charges remain stage 4. Existing laboratory
   manager/ticket grants remain unchanged.
3. **Controlled service launch:** implemented kernel-approved boot/start entries,
   controlled arguments/environment/descriptors, and instance ownership bound to
   process incarnation and image epoch. An ordinary invocation of a signed file
   must not claim an OS service role. Initially use static executables without
   unapproved interpreters, shared libraries or plugins. Successful exec drops
   role authority; failed pre-commit exec preserves the old instance. Init starts
   with its boot role. Its controlled EDU start entry currently bootstraps a role
   without hardware grants; real driver grant/publication integration is stage 4.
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
| 36 | 4 | Required role-policy ABI: 1 (compiled ceilings described below) |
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

## Compiled role-policy ABI 1

`kernel/security/service_policy.cpp` supplies immutable kernel-owned profiles and
allocation-free checks shared with host tests. This is a control-plane contract,
not a new wire manifest. A role number is an index into trusted policy, never a
credential. The later launch owner must bind that profile to an authenticated,
kernel-authorized process incarnation/image before using these checks. Looking
up a signed executable or a profile does not create such an instance.

| Role | Retained instance limit | Device ceiling per instance | Role-wide device ceiling | Privileged requests | Protected endpoints |
| --- | --- | --- | --- | --- | --- |
| init | 1, kernel boot only | None | None | Controlled start/restart of EDU role | None |
| EDU driver | 2 | One reviewed EDU grant, 8 KiB DMA, one DMA object, one IRQ route | Two grants, 16 KiB DMA, two DMA objects, two IRQ routes | None | None |

Two EDU instances allow the existing independent-device/unit fixtures without
giving either process two devices. This is an initial explicit ceiling, not a
discovery assumption. All device eligibility refers to the canonical reviewed
`device::edu::policy` (vendor/device/class/revision and page-level register effects),
not a Q35 identity, BDF, discovered device ordinal or caller-supplied policy. The
rule can narrow the policy's DMA access, IOVA range and object/IRQ limits. The
current runtime still accepts only its fixed arena; a narrower policy allowance
does not promise runtime support for that request. Every future selected device
must independently pass catalog, ownership, whole-group, provider, IOMMU and
retirement admission. No new physical provider is authorized by this table.

`launches` is an exact target-role allowlist: it is the only initial additional
privileged operation. It permits requesting the kernel's configured launch, not
choosing the executable, environment, inherited descriptors, device selectors or
grants. Restart must first satisfy the old instance's cleanup and reuse gates.
There is no wildcard privileged-operation mask, delegation, raw PCI access or
ability to modify profiles. Init has no hardware permission merely because it
can request a driver start. Fork does not create another authorized instance;
the launch integration enforces this along with successful-exec role loss.

The extra budgets cover authority resources, not all process allocations. Normal
task/creation-UID, VM, descriptor and IPC limits still apply independently. Device
grants count exposed grant objects; the existing isolation-group index separately
reserves all blocked siblings and ownership obligations. DMA bytes count retained
DMA backing; they do not mean IOVA span or general heap bytes. MMIO effects/extents
come from the reviewed device policy. Publication counts mean live or reserved
protected listeners, not connected clients or private-scope listeners.

Stage 4 must keep prepared, active, revoking and quarantined grants charged.
A service exit must not reset its per-instance budget or release role-wide
charges. Reclaiming backing and making a device reusable are separate proofs.
The pure `fits`/`instance_fits` checks reject overflow and over-ceiling usage; zero
ceilings deny new allocations. They do not themselves reserve anything. Stage 3
serializes retained-instance accounting; stage 4 must additionally serialize
resource charging across both instance and role totals, retain rollback obligations,
and release only after actual reclamation. This prevents restart from bypassing a
quarantined allocation. Device/publication budget enforcement remains pending.

Protected endpoint rules use exact canonical names (1–63 lowercase ASCII letters,
digits, dots or hyphens), a nonzero protocol version and publish/connect rights.
Names have zero padding; no prefix matching or wildcards. Validation rejects
duplicate role/rule entries, unknown roles/ABI/rights, missing launch targets,
conflicting policy definitions, multiple publishers and absent or version-mismatched
connect targets. Initially protected publishers must be singleton roles;
multi-instance publication needs an explicit namespace/selection design. Neither current role
reserves an OS endpoint: the existing EDU `edu` endpoint lives in a private scope
and still uses descriptor authority. Client admission and transport/queue limits
remain the existing IPC contracts; a future protected connection must additionally
check the role rule. No global service namespace or new IPC ABI is introduced here.

The role-policy ABI versions the interpretation of these fields; permission edits
are trusted kernel-build policy changes. The compiled table is not supplied by the
signature or service. The image record must match the ABI and build trust root.
The entire table and every registered image role are checked before userspace;
validation failure stops startup. Eligibility queries belong at launch/grant setup,
not the device/IPC data path. Mutable policy, independent manager delegation,
untrusted manifests and per-call signature checks remain out of scope.

## Controlled launch and instance lifetime

`TU_SERVICE_CONTROL` (542) has two operations exposed through
`<tunix/service.h>`: `tunix_service_role()` queries the caller's active role, and
`tunix_service_start(role)` requests a compiled start entry and returns a child
PID. Nonzero reserved arguments and unknown operations are rejected. The role ID
is descriptive, not a capability; UID 0, parentage, a copied ID or an ordinary
exec of a signed image cannot authorize START. Only init's active role may start
EDU. Init itself is kernel-boot-only. Capability-mode callers cannot start roles.
The returned child uses ordinary wait/signal supervision; a PID is not a stable
service credential or a grant handle.

The kernel selects exact boot-verified immutable image backing, bypassing pathname
selection. Controlled load requires the expected authenticated role, no ELF
interpreter, and the static relocation path, which rejects external dependencies.
Normal unsigned/dynamic applications keep their existing loader behavior. Init's
startup image now follows this same controlled static-image requirement.

EDU starts with fixed argv `[/bin/edu-driver, --service-bootstrap]`, empty env,
fresh VM/TLS/xstate/shadow stacks, default signal dispositions/mask, cwd `/`, umask
0077 and UID/GID 1 for real/effective/saved IDs, with no supplementary groups.
Its descriptor table is new: fd 0 is absent, fds 1/2 are fresh console descriptions
limited to write/stat, and no other descriptors or legacy device rights are
inherited. The kernel installs these explicit diagnostics; UID 1 cannot open the
console by pathname. The caller supplies no argv, environment, image, device
selector, descriptor, resource ceiling or alternate launch program. Credentials
are an initial compiled launch choice, not an authorization substitute. Normal
task/UID admission still applies. The parent relationship is retained solely for
ordinary supervision; caller signal handlers, file table, cwd, credentials and
limits are not used as the service's startup context.

`service_instance::Ledger` is a pure, externally serialized admission/lifecycle
helper. The kernel uses a short spinlock for its instance charges and role reads;
no allocation, load, user copy or wait runs under that lock. A process-embedded,
noncopyable lease reserves a role slot before image/task preparation and remains
inert until successful load and activation bind it to that process incarnation
and image epoch. Failed preparation drops the unpublished process and its charge.
The caller image mutex serializes START against exec, and termination is checked
again before publication. There is no periodic scan or data-path role lookup.
Lease membership is immutable between process publication and final destruction;
pinned ordinary processes skip this lock entirely during fork/exit and role queries.

Same-process threads use their process role. Ordinary fork gets an independent
process with no role; the lease is never copied. Active role holders cannot create
a separate process using `CLONE_VM` or `CLONE_FILES`: such a process could mutate
the authorized instance's code/data or descriptor authority. Ordinary applications
retain these clone modes, and same-process pthreads remain supported. Fork does
not grant hardware authority; existing device-claim fork restrictions also remain.

Process termination revokes the role, as does successful exec at its commit point
after other threads retire. Failed exec preserves it. Closed leases cannot be
reactivated, even for the same signed image. Instance slots remain charged until
the owning process object is actually destroyed, after its tasks, VM, files,
controller cleanup, wait ownership and remaining process pins have retired. This
intentionally includes zombies, retained ancestry and a live ordinary program
that replaced a role through exec. It is conservative: supervisors must finish
old-process cleanup before expecting that slot back. A start after cleanup is a
new incarnation, not reuse of an old lease. No auto-restart loop is introduced.
`waitpid` may return before the reaper drops its final process pin, so a supervisor
must tolerate a transient `EAGAIN` after wait completion; it is not proof of a leak.

This stage enforces live **instance slots**. It issues no new hardware/IPC grants,
so DMA, IRQ, grant-count and publication charging are still stage 4. That integration
must keep each lease alive through all grant/publication retirement, especially
quarantine; process exit alone is not proof that hardware resources are reclaimable.
The existing laboratory manager path and inherited bootstrap PIT capability remain
separate authority paths pending explicit migration; neither is inherited by a
controlled EDU start. The production EDU bootstrap
reports its role and parks awaiting the later grant integration; it is not yet a
working hardware service through this new entry. With SELF_TESTS=1, that entry instead
exercises startup context, thread/fork behavior, a supervised stop, and exec loss.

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
public-key images and a damaged compiled policy ABI. The real guest must stop
before userspace on every altered image. Serial/command/image-hash evidence remains
under BUILD_DIR. These checks authenticate images and validate profiles; they do
not qualify the unimplemented role grants.

`test-service-policy` runs ASan/UBSan over the production policy implementation,
compiled positive/negative permissions, narrowing, every budget dimension at
overflow/exhaustion, retained-instance limits, malformed registries, policy-ID
aliasing and protected publication/connect conflicts. It also compiles the kernel
implementation and is part of `make test`. WAITPKG, AUTO and masked fallback service
execution remain required regression coverage while building live authority.

`test-service-instance` checks the production ledger with ASan/UBSan: preparing,
active and revoked limits; wrong-ledger/incarnation/image denial; rollback,
retained charges, repeated reuse and terminal identity values. It is in `make test`.
`test-service-launch` includes the pinned-capable BIOS service suite;
`test-service-launch-uefi` exercises the same launch and service wait contracts
under OVMF. Use `SERVICE_TEST_WAIT=waitpkg` explicitly on the N100, alongside AUTO
and masked fallback. Guest tests check poisoned caller context, root/fork/ordinary
signed-exec denial, same-process threads, clone-sharing refusal, failed/successful
exec, two-instance exhaustion, termination and repeated restart. The existing
production image/tampering suites also require init's active role. These are VM
functional checks, not performance or physical-hardware qualification.

The N100 qualification passed the full host suite, BIOS/OVMF launch checks,
production image/policy tampering suites, and the existing EDU DMA/IRQ suites.
Pinned two-vCPU WAITPKG runs recorded 2,042 worker hardware attempts on BIOS and
2,021 on OVMF, both with zero PAUSE fallback and common-TSC/CPL3 qualification.
AUTO and explicitly masked fallback also passed. Local serial, result and affinity
evidence is retained under `build/service-launch-evidence/`.
