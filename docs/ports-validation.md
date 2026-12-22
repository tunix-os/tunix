# Testing ports and the SDK {#ports_validation}

Run host checks before launching guest tests. Use separate build directories
for different LTO settings. Run one guest at a time.

| Change | Command | What to check |
| --- | --- | --- |
| Recipe, source archive or dependency | `make -j32 test-ports` | Archive handling, staged paths, ownership, binary reuse and ABI changes |
| Compiler wrapper or sysroot | `make -j32 test-sdk-tools` | Relocation, compiler identity, host-path rejection and isolated dependency lookup |
| Individual port | `make -j32 port-test PORT=bash` | Substitute the recipe name. Check the target package before testing it in the guest. |
| Runtime or loader | `make -j32 test-sdk`, then `make -j32 test-sdk-uefi` | Startup, shared libraries, TLS, threads and dynamic loading |
| Installed packages | `make -j32 test-tpkg-tools`, then `make -j32 test-tpkg-tools-uefi` | Package transactions and recovery on the writable image |

## Reproducing a package selection

Use `make -j32 ports-plan PORT=name` against the existing demo SDK to see
why a binary can be reused. For an isolated build, select the same
`BUILD_DIR` for planning and testing. Add `TPKG_BINARY_ONLY=1` to detect
missing compatible packages before starting a large build.

See [package identity and dependencies](tpkg.md), [building ports](ports.md)
and [LTO profiles](build-lto.md). A successful host build still requires
guest execution to check the loader, system calls and service integration.
