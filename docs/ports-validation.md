# Ports and SDK qualification {#ports_validation}

## November 12, 2026: AMD host, KVM

Wave 1 was qualified on the Ryzen 9950X with the maintained QEMU fork. Guest
tests ran sequentially. These are functional results, not storage/network speed
measurements or physical Intel N100 qualification.

| Coverage | Result |
| --- | --- |
| Full host `make test` suite | Passed |
| Relocated SDK, target identity and compiler-version refusal | Passed |
| Native libraries, host-path rejection, partial links and isolated pkg-config | Passed |
| Ordered patches, archive hashes, source preservation and dependency/staging caches | Passed |
| Shared libc, plugin constructors/TLS, pthreads, IFUNC, fork/exec and dlclose | BIOS/UEFI passed, with LTO off and with user/kernel LTO on |
| Packaged reduced Bash through configure/build/staging | Executed successfully from the ext2 root |
| Existing Bash and SDK-built static BusyBox | PS/2 shell, editing, jobs and exit passed |
| Services | Required MWAITX, AUTO and masked fallback passed |
| Protected multiple NICs | Intel/AMD IOMMUs, BIOS/UEFI, one/two engines: all eight passed |
| USB BusyBox shell | Intel/AMD IOMMUs, BIOS/UEFI: all four passed |
| Root-image assembly | Package overlay and complete recovery inventory verified in ext2 |
| Root-image metadata | Modes, root ownership and paths containing spaces verified |
| Doxygen | Developer-guide hierarchy checked; no warnings |

Required MWAITX recorded nonzero worker and dispatcher hardware attempts with
zero PAUSE fallback. Masked AUTO recorded zero hardware attempts and successful
fallback. This does not replace native WAITPKG qualification on the N100.

Reproduce SDK and package coverage with:

```
make -j32 test
make -j32 test-sdk-tools
make -j32 port-test PORT=bash
make -j32 test-sdk-uefi
make -j32 test-sdk BUILD_DIR=build/sdk-lto USER_LTO=1 KERNEL_LTO=1
make -j32 test-sdk-uefi BUILD_DIR=build/sdk-lto USER_LTO=1 KERNEL_LTO=1
```

Use the host's qualified service backend and profile settings from AGENTS.md for
service execution. Relevant logs use the `build/wave1-*` prefix; generated guest
serial, filesystem checks, flags and hardware records live under
`build/ports-vm`, `build/wave1-lto/ports-vm`, and existing device test directories.
Disposable raw disk copies are not required to repeat the tests.

Shared libc is functionally qualified as one runtime per process. The existing
loader still stages DSO text into anonymous mappings; cross-process executable
page sharing and demand-mapped DSO loading remain a separate VM/image-lease
task. See [current contracts and limits](ports.md).
