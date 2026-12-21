# Service identity and initial kernel authority

The accepted initial architecture makes the kernel the chief grant authority for
first-party OS services. A build-approved executable identifies a service role;
a compiled kernel role profile defines its maximum hardware, resource,
privileged-operation and protected-service-publication permissions. The kernel
authorizes particular running instances through a controlled launch path.
Being signed does not make ordinary exec acquire those permissions.

Delegation to a future policy service remains possible within an explicit kernel
ceiling. That service need not possess the build-signing private key. Ordinary
applications and private IPC services do not require OS-service endorsement.
Device discovery, complete ownership, reviewed providers, resource budgets,
IOMMU/IRQ protection and retirement remain mandatory after image authentication.

Image authentication identifies the initial executable. Active roles use
static images and the libc loader refuses runtime loads. The kernel also
blocks executable anonymous, shared and raw file mappings, writable-to-executable
transitions and [JIT compilation](process-address-space.md#generated-code)
for these roles. W^X and CET apply independently.

Treat a compromised signed service as a holder of its existing grants. Every
privileged request needs kernel authorization even when the client uses an
approved library.

## Executable naming

Core userspace subsystem services use the `-srv` suffix. Device-specific driver
services use `-drv`: central input handling is `input-srv`, while a future Xbox
controller driver would use `-drv`. The distinction is responsibility and
specificity, not whether a process owns MMIO/DMA. Ordinary userland daemons
conventionally end in `d` (for example, `sshd`); that convention is advisory.

| Executable | Responsibility | Signed role |
| --- | --- | --- |
| `init` | Controlled launch and supervision | 1 |
| `terminal-srv` | Terminal line discipline and screen state | 4 |
| `input-srv` | Central input handling, HID decoding, layout, repeat and LEDs | 5 |
| `compat-srv` | Optional observation compatibility views | 6 |
| `stream-srv` | Service-backed stream qualification provider | 7 |
| `network-srv` | IPv4/IPv6 network stack and interface management | 8 |
| `user-srv` | Local accounts, password policy and login roster | 9 |
| `storage-srv` | Authenticated scoped disk grants and layout sessions | 10 |
| `display-srv` | Seat, output ownership and compositor handoff | 12 |
| `device-srv` | [Device discovery, devfs policy and driver preferences](device-management.md) | 13 |
| `edu-drv` | EDU device qualification driver | 2 |
| `e1000e-drv`, `virtio-net-drv` | Intel and virtio NIC drivers | 3 |
| `rtl8169-drv` | Reviewed Realtek NIC driver | 3 |
| `virtio-gpu-drv` | Protected virtio display control queue and scanout | 11 |
| `intel-gpu-drv` | Intel display modesetting and scanout | 11 |

**Signed roles and [Unix accounts](multi-user.md) have separate numbers.**
For example, `device-srv` has role 13 and runs as UID/GID 12. Assigning
file ownership or group membership never gives a process a signed role.

The embedded and disk roots both install services in `/sbin` and drivers in
`/usr/libexec/drivers`. ELF build artifacts and controlled launches use the
same names. The naming convention leaves init and client commands such as
`nic-info`, `compat-run` and `service-demo` unchanged.

Each NIC executable has its own authenticated image and uses the NIC role.
Device launch selects the image from the discovered provider and grants the
exact catalog record used for that selection.

Fresh recovery and disk images use these names without legacy aliases. Existing
persistent roots are not rewritten by a build: refresh their OS inventory with
the [root bundle](nvme.md), then remove obsolete service executables once the
replacement files are verified. Historical test-result filenames retain their
original names.

## Authority layers

1. **Image authentication:** Ed25519 verification of a domain-separated service
   record containing the full ELF's SHA-512 digest, role, ABI versions and build
   identity. Every embedded role image is checked in ordinary kernel thread
   context before any userspace execution. A failed
   check stops startup. Exact immutable image spans subsequently identify the
   verified role without rehashing on every exec. This supplies identity only.
2. **Compiled role profiles:** implemented metadata and checked policy helpers
   define hardware-policy eligibility, budgets,
   protected publication/connect permissions, permitted privileged operations and
   instance limits. Boot validates the complete table before publishing image
   identities. Controlled launch accounts for retained instances; device grants
   apply resource charges. Existing laboratory manager/ticket grants remain a separate test path.
3. **Controlled service launch:** implemented kernel-approved boot/start entries,
   controlled arguments/environment/descriptors, and instance ownership bound to
   process incarnation and image epoch. An ordinary invocation of a signed file
   must not claim an OS service role. Initially use static executables without
   unapproved interpreters, shared libraries or plugins. Successful exec drops
   role authority; failed pre-commit exec preserves the old instance. Init starts
   with its boot role. Its EDU and NIC entries support a grant-free bootstrap and a controlled hardware service.
   The singleton terminal and input entries are software-only, with no device policy.
   The compatibility and opt-in stream entries reuse the controlled provider
   launch and connection-directory path. Stream grants no hardware, mount,
   protected-name publication or child-launch rights.
4. **Grant and publication integration:** implemented for reviewed EDU and 82574L
   providers with VT-d or AMD-Vi. The kernel issues restricted operating and private publication handles,
   reserves instance/role resource budgets, and retains charges through revocation
   and quarantine. The private endpoint is bound to the process/image; no global
   name is granted. Runtime device queues and IPC do not perform cryptographic
   verification. Physical providers and global endpoint issuance remain gated.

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
| 28 | 4 | Signed role number from the executable table above |
| 32 | 4 | Required image ABI: 1 |
| 36 | 4 | Required role-policy ABI: 1 (compiled ceilings described below) |
| 40 | 8 | Exact nonzero ELF byte length across the embedded linker extent |
| 48 | 32 | Build identity |
| 80 | 64 | SHA-512 of the ELF |
| 144 | 16 | Reserved, must be zero |
| 160 | 64 | Ed25519 signature over bytes 0 through 159 |

The kernel separately embeds a 64-byte trust object: a 32-byte Ed25519 public key
followed by the expected 32-byte build identity. The expected role comes from the
kernel's embedded-image entry, not the supplied record. Unknown versions, suites,
roles, reserved bits, lengths, ABI versions and build identities are rejected.
The signature is checked before hashing the bounded ELF. Authentication cannot
be downgraded to unsigned execution for any registered service image.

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
credential. The launch owner binds that profile to an authenticated,
kernel-authorized process incarnation/image before using these checks. Looking
up a signed executable or a profile does not create such an instance.

| Role | Retained instance limit | Device ceiling per instance | Role-wide device ceiling | Privileged requests | Protected endpoints |
| --- | --- | --- | --- | --- | --- |
| init | 1, kernel boot only | None | None | Controlled service and driver launch | None |
| EDU driver | 2 | One reviewed EDU grant, 8 KiB DMA, one DMA object, one IRQ route | Two grants, 16 KiB DMA, two DMA objects, two IRQ routes | None | None |
| NIC and GPU drivers | Two retained instances per eligible device in the role | One exact hardware grant under its provider policy | Scales with the discovered count and per-instance budget | None | None |
| Device service | 1 | No device grants | No device grants | Request a metadata scan, publish policy for a complete generation, answer reloads | None |
| Terminal service | 1 | No device grants | No device grants | None | None |
| Input service | 1 | No device grants | No device grants | None | None |
| Account service | 1 | No device grants | No device grants | Explicit root software-provider exception | Private account listener |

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

### Budget charging and reclamation

The extra budgets cover authority resources, not all process allocations. Normal
task/creation-UID, VM, descriptor and IPC limits still apply independently. Device
grants count exposed grant objects; the existing isolation-group index separately
reserves all blocked siblings and ownership obligations. DMA bytes count retained
DMA backing; they do not mean IOVA span or general heap bytes. MMIO effects/extents
come from the reviewed device policy. Publication counts mean live or reserved
protected listeners, not connected clients or private-scope listeners.

Prepared, active, revoking and quarantined grants remain charged. Service exit
cannot reset per-instance or role-wide charges. The serialized instance ledger
reserves the complete reviewed device bundle before grant publication: one grant,
8 KiB DMA capacity, one DMA object and one IRQ route. These are reserved ceilings,
so even a not-yet-prepared grant consumes its whole bundle.

Reclamation releases
the bundle only after the final grant object loses every reference and its DMA,
IOMMU publications and group obligations are retired. Reclaiming backing and making
a device reusable remain separate proofs. This conservative bundle avoids a second
partial-allocation accounting protocol for the fixed EDU arena.

The ledger checks overflow and both instance/role ceilings under one short lock.
A separate owning process pin follows the resource charge, independently of the
CPU mapping/operating-owner pin. CPU detachment can release the latter without
losing the role charge. Quarantine keeps the former indefinitely; collecting the
process with waitpid cannot bypass it. Failed unpublished starts revoke grants,
close their files and detach their address spaces explicitly so retained grant
pins cannot create a process/file ownership cycle. Actual hardware cleanup still
runs through the existing asynchronous retirement worker.

### Protected endpoint names

Protected endpoint rules use exact canonical names (1–63 lowercase ASCII letters,
digits, dots or hyphens), a nonzero protocol version and publish/connect rights.
Names have zero padding; no prefix matching or wildcards. Validation rejects
duplicate role/rule entries, unknown roles/ABI/rights, missing launch targets,
conflicting policy definitions, multiple publishers and absent or version-mismatched
connect targets. Protected publishers must be singleton roles;
multi-instance global publication needs an explicit namespace/selection design.

No current role reserves a global OS endpoint: the existing EDU `edu` endpoint lives in a private scope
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

`service_policy::Launch` is the compiled startup description for an authorized
role: executable label, bootstrap/hardware entry arguments, UID/GID, umask,
private endpoint name and reviewed device-policy ID. Boot validates these bounded
fields against the role profile, rejects duplicate entries and requires an entry
for every permitted launch target. The executable label supplies argv only;
the loader still selects exact authenticated backing by role. Credentials and
endpoint naming no longer live in EDU-specific branches of process/IPC code.
The common fixed descriptor layout and empty environment remain intentional.
Adding a role requires a reviewed compiled description and provider, not a user
manifest or a new policy language. The current descriptions cover the hardware
service launch family; init remains kernel-boot-only.

### Controlled launch API

`<tunix/service.h>` exposes these operations through `TU_SERVICE_CONTROL` (542).

| Operation | Result on success |
| --- | --- |
| `tunix_service_role()` | Reports the caller's active role. |
| `tunix_service_start(role)` | Starts the grant-free bootstrap and returns its child PID. |
| `tunix_service_start_device(role, &result)` | Starts the hardware entry. Returns zero and fills in the PID, connect-only scope, stop/ready pipes, UID and nonzero process incarnation. The incarnation identifies the protocol instance. |
| `tunix_service_restart_device(role, scope, &result)` | Replaces a retired provider behind the existing private connection directory. |
| `tunix_service_query(scope, &identity)` | Reports the live PID, UID and incarnation. Available in capability mode; confers no launch or publication authority. |

Nonzero reserved arguments and unknown operations are rejected.

The role ID
is descriptive, not a capability; UID 0, parentage, a copied ID or an ordinary
exec of a signed image cannot authorize START. Only init's active role may start
EDU, NIC, terminal or input services. Init itself is kernel-boot-only. Capability-mode callers cannot start roles.

The returned child uses ordinary wait/signal supervision; a PID is not a stable
service credential or a grant handle.

#### Executable selection and bootstrap arguments

Core services use boot-verified immutable backing. Controlled PCI driver launch
can also select an independently endorsed executable from the mounted root. The
kernel verifies a private snapshot and loads those same bytes. See
[driver package admission](tpkg.md#userspace-driver-packages) for trust and fallback. Controlled load requires the expected authenticated role, no ELF
interpreter, and the static relocation path, which rejects external dependencies.
Normal unsigned/dynamic applications keep their existing loader behavior. Init's
startup image now follows this same controlled static-image requirement.

The grant-free EDU bootstrap starts with fixed argv `[/usr/libexec/drivers/edu-drv, --service-bootstrap]`, empty env,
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

#### Instance lifetime

`service_instance::Ledger` is a pure, externally serialized admission/lifecycle
helper. The kernel uses a short spinlock for its instance charges and role reads;
no allocation, load, user copy or wait runs under that lock. A process-embedded,
noncopyable lease reserves a role slot before image/task preparation and remains
inert until successful load and activation bind it to that process incarnation
and image epoch.

Failed preparation drops the unpublished process and its charge.
The caller image mutex serializes START against exec, and termination is checked
again before publication. There is no periodic scan or data-path role lookup.
Lease membership is immutable between process publication and final destruction;
pinned ordinary processes skip this lock entirely during fork/exit and role queries.

Same-process threads use their process role. Init may fork an independent
ordinary process with no role; the lease is never copied. Hardware-role processes
cannot fork, even before a grant exists or after its CPU mappings retire. This
prevents copying provider endpoints or shared request buffers into an unendorsed
child. Use same-process workers or a separately authorized launch instead. Active role holders cannot create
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
that replaced a role through exec.

It is conservative: supervisors must finish
old-process cleanup before expecting that slot back. A start after cleanup is a
new incarnation, not reuse of an old lease. No auto-restart loop is introduced.
`waitpid` may return before the reaper drops its final process pin, so a supervisor
must tolerate a transient `EAGAIN` after wait completion; it is not proof of a leak.

## Controlled hardware entry and private publication

START_DEVICE uses the same static authenticated image and fresh process state.
The kernel chooses a free binding matching the compiled launch policy, then runs the existing whole-group
admission and revalidation before installing an operating handle. No caller BDF,
manifest, policy, ticket, arguments or inherited descriptors enter this path.
The trusted provider must still establish acquisition, complete requester coverage,
IOMMU protection and reuse. EDU uses the qualified laboratory adapter
(`IOMMU_USER_LAB=1`); reviewed virtual NICs also use normal boot-owned protection.
A missing eligible binding returns ENODEV. This does not claim arbitrary physical
device assignment. The old laboratory manager/ticket and
bootstrap PIT paths remain separate; neither is inherited by controlled services.

Fixed argv is `[/usr/libexec/drivers/edu-drv, --service-device, <incarnation>]`, with the decimal
incarnation generated by the kernel. The new descriptor table has:

| Descriptor | Authority |
| --- | --- |
| 0 | Image-bound operating handle: ioctl/poll/stat |
| 1, 2 | Fresh write/stat console diagnostics |
| 3 | Private publication scope: write/stat, exact endpoint `edu` |
| 4 | Read/poll/stat stop pipe; EOF requests shutdown |
| 5 | Write/stat ready pipe; one byte follows device activation/listen |

The caller receives a private connect-only directory and supervision pipe handles.
No operating/supervisor handle is returned to init. The scope, pipes and device
bundle are created before child execution; output copy failure publishes no child
or caller descriptors and retires all prepared authority. Output descriptor values
are tentative until successful syscall return. As with ordinary Unix creation,
a concurrently terminating caller may leave an orphan; ordinary process reparenting
and endpoint closure handle supervision. No automatic restart policy is added.

Private and controlled discovery metadata use independent byte budgets derived
from managed RAM. Current and retiring directory incarnations stay charged
until final release. Active role admission still follows the signed launch
policy. The signed account writer retains root DAC for its store and home
creation. It may approve a [one-use account switch](account-exec.md) for a
foreground login. Its own process cannot exec another image or acquire
machine-management authority for power, tuning writes, raw storage, mount
or network configuration.

Each publication scope stores the exact publisher PID, incarnation, image epoch and
role. Publication and accept check that owner, and connection refuses a retired
publisher. The publication file, listener and accepted server transports have
mandatory CLOEXEC; descriptor duplication cannot clear it. These anonymous IPC
objects are not transferable through SCM_RIGHTS under the existing VFS leaf-object
policy.

Hardware roles cannot fork, preventing endpoint or shared-ring inheritance.
Successful exec retires hardware, closes provider endpoints and replaces the old
address space; old publication scopes cannot be republished. Ordinary private scopes retain
their existing semantics. No globally reserved name or global publication charge
is introduced: the compiled global endpoint lists remain empty.

The existing copied/shared reference protocol authenticates peer PID and expected
UID, then matches the kernel-selected instance in setup. The client API has an
optional expected-service UID, defaulting to its own UID for existing callers.
Controlled EDU uses UID 1 and initially admits UID-0 clients possessing its private
connect scope. Init can pass that connection authority through ordinary fork and
explicit exec inheritance; possession does not grant hardware or publication
rights. A future application launcher can distribute these scopes more narrowly.

The driver enters capability mode after device preparation and listener setup,
then serves real DMA/IRQ requests using the existing bounded workers and transport.
Only control-plane launch/connect checks consult role state; neither per-request
execution nor DMA/IRQ handling verifies signatures. Shutdown, failure and kill
feed the same revoke/retirement machinery as existing device grants.

The grant-free production bootstrap still reports its role and parks. With
SELF_TESTS=1 it exercises fixed startup state, thread support, fork refusal,
failed-exec preservation, a supervised stop and successful-exec role loss.

## Private connection handoff and supervision

A controlled launch's connection descriptor names a private directory owning one
publication-scope reference. Init can hand it to applications through ordinary
fork and explicit exec inheritance. It is nontransferable through SCM_RIGHTS:
allowing arbitrary IPC-object transfer would require a separate reference-cycle
solution. There is no global service lookup or ambient connection privilege.

Only the exact original supervisor process/incarnation/image, with an active
launch permission, can retarget that directory. Replacement refuses a live
provider. It prepares a completely new authenticated process, scope and hardware
bundle; failed output/descriptor publication preserves the original directory.
The supervisor image mutex serializes replacement transactions. A short directory
lock swaps the current scope only after successful descriptor commit. Readers pin
a snapshot; neither process lookup nor user copies run under that lock. Ordinary
private scopes are unaffected.

Existing connections keep their original peer and fail when it disappears. Clients
can query the inherited directory, connect, and check PID/UID plus protocol instance.
A query/connect race may fail authentication; the client may retry setup with a
fresh snapshot. Submitted requests with unknown outcomes must never be replayed
implicitly. Startup readiness is announced by the driver through its pipe; init
can notify existing clients after replacement becomes ready. Retargeting itself
is not proof that the new listener is already serving.

`userspace/services/supervisor.hpp` supplies a small init-owned helper. It waits
for readiness with a deadline, reports waitpid status, requests shutdown via EOF,
and escalates to SIGKILL after a configurable grace period. Final wait still obeys
kernel retirement and is not a hard real-time guarantee. Explicit restart reuses
the directory, with bounded retries for retained role/group cleanup.

There is no
automatic crash loop, restart budget service, dependency graph or transparent RPC
replay. Hardware directories retain immutable catalog epoch/record identity;
replacement must reacquire that exact binding. Quarantine cannot redirect a
supervisor to another card. Other supervised devices may continue if their shared
hardware containment scope permits it. The supervisor owns its descriptors and
child wait status; callers must not close or reap them independently.

Controlled hardware charging also reserves a per-role/device retained-instance
partition (two slots), released only with final process reclamation. Releasing a
grant or revoking a role does not free this slot. The NIC role has four total slots
and four bundles for two reviewed devices; unbound bootstrap roles still consume
the global role limit. The existing trusted launch policy remains authoritative;
these quotas neither admit new devices nor confer delegation rights.

Guest coverage includes a confined ordinary client that retains only connection
and coordination handles, copied requests before replacement, shared requests
afterward, stale-identity rejection, unauthorized/live replacement refusal,
failed-copyout rollback and forced shutdown of a stopped provider. Quarantine
coverage now reuses the same directory while the original dead role remains charged.
BIOS/OVMF execution, merged-group refusal, multifunction exclusion, quarantine,
the full host suite and pinned WAITPKG/AUTO/masked-fallback service regressions
passed. Local logs and affinity reports are under `build/service-framework-evidence/`.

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

`make -j32 test-service-signing` runs ASan/UBSan against the production verifier,
RFC 8032 known answers, SHA-512 padding/block/large-input comparisons, every-byte
record/trust tampering, malformed bounds, image changes, role/ABI/build binding,
OpenSSL interoperability, stable/concurrent key reuse and missing/insecure keys.
It also checks vendored file hashes and compiles the kernel implementation.
It is part of `make test`; `check-gpr` covers both vendor translation units.
Unused signing/key-generation primitives are discarded from the kernel link.

`test-service-images` and `test-service-images-uefi` run two-vCPU KVM boots of a
production service-demo image. They require a ready device manager, then boot
variants with a damaged signature, altered init or device manager, changed
public key and invalid policy ABI. Every altered image must stop before
userspace. Serial output, commands and kernel hashes stay under `BUILD_DIR`.
Hardware grants have their own tests below.

`test-service-policy` runs ASan/UBSan over the production policy implementation,
compiled positive/negative permissions, narrowing, every budget dimension at
overflow/exhaustion, retained-instance limits, malformed registries, policy-ID
aliasing and protected publication/connect conflicts. It also compiles the kernel
implementation and is part of `make test`. WAITPKG, AUTO and masked fallback service
execution remain required regression coverage while building live authority.

`test-service-instance` checks the production ledger with ASan/UBSan: preparing,
active and revoked limits; wrong-ledger/incarnation/image denial; rollback,
retained charges, repeated reuse and terminal identity values. It is in `make test`.
Resource tests additionally exercise complete bundle charges, both ceilings,
wrong-owner release, overflow, and refusal to reclaim a charged revoked lease.
`test-service-launch` includes the pinned-capable BIOS service suite;
`test-service-launch-uefi` exercises the same launch and service wait contracts
under OVMF.

Use `SERVICE_TEST_WAIT=waitpkg` explicitly on the N100, alongside AUTO
and masked fallback. Guest tests check poisoned caller context, root/fork/ordinary
signed-exec denial, same-process threads, clone-sharing refusal, failed/successful
exec, two-instance exhaustion, termination and repeated restart. The existing
production image/tampering suites also require init's active role. These are VM
functional checks, not performance or physical-hardware qualification.

`test-device-userspace` and `test-device-userspace-uefi` run the new controlled
hardware entry in tunix, not a host simulation: rejected unendorsed callers,
failed output copy cleanup, fixed startup handles, protected publication, copied
and shared DMA/IRQ requests, two live role bundles, ceiling refusal, restart,
stale-scope refusal and independence from legacy-manager death. The group and
multifunction targets additionally check merged-group refusal and concurrent
sibling exclusion. The two-unit fixture exercises the same entry on independent
live VT-d engines.

`test-service-device-quarantine` and its `-uefi` variant use the retirement image.
The host sets only the explicit EDU missing-readback fixture; tunix launches,
kills and collects the driver, then checks for a fault with the original
binding retained. Restart through that directory fails. The independent device
gets its own directory and can restart there. A third role is refused even for
a grant-free launch. The quarantined role slot and 8 KiB remain charged after
`waitpid`.
The ordinary retirement suite still checks delayed DMA, missing reuse proof,
manager loss and cleanup through the legacy test adapter.

The N100 stage-4 qualification passed the full host suite and GPR audit, BIOS/OVMF
controlled hardware and quarantine tests, group refusal, multifunction exclusion,
two-unit VT-d and the ordinary BIOS retirement suite. Pinned two-vCPU WAITPKG
service runs recorded 2,032 worker hardware attempts on BIOS and 1,787 on OVMF,
both with zero PAUSE fallback and common-TSC/CPL3 qualification. AUTO and explicitly
masked fallback passed; the latter recorded zero hardware attempts. Local logs,
serial/fixture evidence, hashes and affinity reports are indexed under
`build/service-grant-evidence/`. These are functional VM results; physical handoff,
AMD-Vi, global protected endpoint issuance and manager delegation remain outside
this qualification.

## First real-device interface

The same compiled launch and private supervision path now supports the signed
82574L raw NIC service, role 3, UID/GID 2, endpoint `ethernet`. Its provider keeps
reset/configuration/IRQ control in the kernel and exposes queue registers plus a
bounded DMA arena to ring 3. See [the NIC contract](nic.md) for the raw protocol,
BIOS/OVMF validation, and physical qualification limits. No networking layers
are implemented. This expansion does not introduce a policy-manager hierarchy,
mutable role profiles or a global service namespace.

## Terminal software role

| Terminal role boundary | Policy |
| --- | --- |
| Launch | Init starts `/sbin/terminal-srv` before ordinary applications, with UID/GID 3, umask 0077 and a fixed bootstrap argument. Ordinary exec of the signed path remains unprivileged and exits with code 77. |
| Diagnostics and input | Issue fresh attenuated diagnostic descriptors. Authenticate the active role and registered owner before fetching bounded requests or input or emitting display output. |
| Native GPU lookup | Supply one lookup descriptor on FD 0, bound to terminal incarnation, image and selected GPU. After retirement, signed init may offer a new descriptor to the current owner. A live presentation session rejects replacement. [Native console contract](terminal-screen.md#native-virtio-console) |
| Job control | Permit INT, QUIT or TSTP only for the kernel's current foreground group. The role has no arbitrary signal-target, device, protected-name or delegated-launch authority. |

Hardware START_DEVICE rejects the software entry. Exec/exit revokes its terminal
binding, wakes clients with EIO/HUP, and keeps the singleton ledger slot charged
through normal process reclamation. Init does not automatically restart it.
The native suite checks singleton refusal, ordinary-role denial, blocked-client
service loss and explicit restart after collection. See [job control](job-control.md)
for transport, lifetime and authority rules, and [direct terminal I/O](terminal-direct.md)
for the implemented shared path and mediated fallback.

## Input software role

The optional USB_BOOT input entry uses role 5, UID/GID 4 and
`/sbin/input-srv`. It receives immutable HID interface descriptions, copied
reports and bounded asynchronous Output requests, never raw controller registers
or DMA/IRQ grants. The active process/image binding gates all raw-input operations.
Init can observe readiness but cannot consume reports. Input and terminal roles
alone can enroll in their private shared ring; its mappings close together on
peer retirement, and fork inherits inert pages without role authority. No public
raw-input endpoint or ordinary application subscription is granted. See [USB input](usb.md)
for bounds, loss handling, keyboard interpretation and qualification commands.

### Network bootstrap authority

Role 8 uses controlled `START_NETWORK` with a list of NIC scopes owned by its
init supervisor. An empty list starts a loopback-only provider. Two retained role slots permit replacement overlap; it has no
hardware grants, launch rights or protected endpoint rights. Process/image-bound
scope snapshots and immutable accepted-peer attestation supply NIC access without
trusting a numeric UID. Fork is refused; threads remain supported. See the
[delegation contract](nic.md#delegation-and-replacement) for descriptor,
exec, rollback and provider-loss semantics. Normal init supplies the scopes of the NIC drivers it has started.

Role 9 account-service trust, login admission and conventional root-file authority
are described in [accounts and console logins](multi-user.md).
