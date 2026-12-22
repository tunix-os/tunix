# Upstream integration {#guide_dependencies}

Tunix-specific integration notes for maintained dependencies. These pages do
not include the upstream implementations in the API reference.

- @subpage md_docs_2crypto-provenance "Cryptographic source provenance"
- @subpage md_third__party_2lz4_2README_8tunix "LZ4 block codec"
- @subpage md_third__party_2uacpi_2README_8tunix "uACPI in tunix"
- @subpage md_third__party_2monocypher_2README_8tunix "Monocypher integration"
- @subpage md_third__party_2i915_2README_8tunix "Intel display firmware provenance"
- @subpage md_third__party_2rtl8169_2README_8tunix "Realtek firmware provenance"
- @subpage md_qemu_2README_8tunix "Tunix development patches"

## Host libraries for differential tests

| Test target | Host dependency on Debian/Ubuntu | Tunix implementation under test |
| --- | --- | --- |
| `test-fortuna` | `libssl-dev` (headers and libcrypto) | Kernel SHA-256 and ChaCha20 |
| `test-compression`, `test-compression-tsan` | `liblz4-1` (`liblz4.so.1` at runtime) | Pinned freestanding LZ4 block codec |

These libraries supply independent results on the host. The kernel links its own implementations.
